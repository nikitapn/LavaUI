import LavaExplorerCore
import LavaProjectCore
import LavaUI

/// A tab in one pane's strip: the same document can have a tab in two.
struct PaneTab: Hashable {
    var pane: Int
    var document: Int
}

/// Where a dragged tab would go if it were let go of now.
struct TabDropTarget: Equatable {
    var paneID: Int
    /// The edge of the pane a new pane would split off on; nil for into it.
    var side: PaneSide?
    /// Its place among the pane's tabs, when over its strip.
    var gap: Int?
    /// Where to draw the bar for that place.
    var caretX: Float?
}

struct TabDrag: Equatable {
    var documentID: Int
    /// The pane whose strip it was picked up from.
    var sourcePaneID: Int
    var title: String
    /// Nil over anywhere a drop would do nothing.
    var target: TabDropTarget?
}

/// Dragging a tab: along its own strip to reorder, into another pane's strip
/// or onto its middle to move it there, and onto a pane's edge to split that
/// pane with the tab in the new half — LavaExplorer's tab drag, over the
/// editor's panes. A tab moved out of a pane leaves it; a pane left with no
/// tabs closes.
extension EditorSession {
    func dragTab(_ id: Int, in paneID: Int, _ value: DragGestureValue) {
        switch value.phase {
        case .began:
            guard let document = documents.first(where: { $0.id == id }) else { return }
            // Everything a tab does acts on the focused pane.
            if paneID != focusedPaneID { focusPane(paneID, keyboard: false) }
            // A strip the wheel scrolled has moved its tabs without a layout
            // pass; one pass puts their frames right before a gap is asked for.
            ViewInvalidation.markNeedsLayout()
            tabPanTime = FrameScheduler.now()
            tabDrag = TabDrag(documentID: id, sourcePaneID: paneID, title: document.name,
                              target: dropTarget(for: id, from: paneID, x: value.x, y: value.y))
        case .changed:
            ViewInvalidation.markNeedsLayout()
            updateTabDrag(x: value.x, y: value.y)
        case .ended:
            guard let drag = tabDrag, drag.documentID == id else { return }
            tabDrag = nil
            if let target = drag.target { drop(drag, on: target) }
            ViewInvalidation.markDirty()
        }
    }

    /// Each frame while a tab is dragged: scrolls the focused strip when the
    /// pointer rests at its end, and follows the tabs that moves.
    func advanceTabDrag() {
        guard tabDrag != nil else { return }
        let now = FrameScheduler.now()
        let dt = min(0.05, max(0, now - tabPanTime))
        tabPanTime = now
        let pointer = PointerState.window
        guard pointer.y >= tabViewportFrame.y,
              pointer.y <= tabViewportFrame.y + tabViewportFrame.h else { return }
        let direction: Float = pointer.x < tabViewportFrame.x + 24 ? -1
            : (pointer.x > tabViewportFrame.x + tabViewportFrame.w - 24 ? 1 : 0)
        if direction != 0 {
            tabScroll.scroll(to: tabScroll.offset + direction * 480 * Float(dt))
        }
        updateTabDrag(x: pointer.x, y: pointer.y)
    }

    private func updateTabDrag(x: Float, y: Float) {
        guard var drag = tabDrag else { return }
        let target = dropTarget(for: drag.documentID, from: drag.sourcePaneID, x: x, y: y)
        guard target != drag.target else { return }
        drag.target = target
        tabDrag = drag
    }

    /// The panes a tab can be dropped on: those on screen.
    private var droppablePanes: [EditorPane] {
        guard isSplit, !showsOnlyFocusedPane else { return [focusedPane] }
        return paneLayout.paneIDs.compactMap(pane)
    }

    private func dropTarget(for id: Int, from source: Int, x: Float, y: Float) -> TabDropTarget? {
        for pane in droppablePanes {
            if let strip = stripFrames[pane.id], Self.contains(strip, x: x, y: y) {
                return stripTarget(for: id, from: source, in: pane, strip: strip, x: x)
            }
        }
        for pane in droppablePanes {
            guard let frame = paneFrames[pane.id], Self.contains(frame, x: x, y: y) else { continue }
            let side = PaneDropZone.side(atX: x, y: y, in: PaneRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h),
                                         stripHeight: 0)
            let tabs = tabs(of: pane).map(\.id)
            if let side {
                // A pane's only tab split off it would leave it empty.
                if pane.id == source, tabs == [id] { return nil }
                return TabDropTarget(paneID: pane.id, side: side)
            }
            // Into the pane it is already in changes nothing.
            if pane.id == source { return nil }
            return TabDropTarget(paneID: pane.id)
        }
        return nil
    }

    /// Over a strip: a place among its tabs — a reorder in the tab's own
    /// pane, a position in another's.
    private func stripTarget(for id: Int, from source: Int, in pane: EditorPane,
                             strip: CanvasFrame, x: Float) -> TabDropTarget {
        let isPinned = documents.first(where: { $0.id == id })?.tabState == .pinned
        let remaining = tabs(of: pane).filter { $0.id != id }
        let frame = { (document: EditorDocument) in self.tabFrames[PaneTab(pane: pane.id, document: document.id)] }
        let proposed = remaining.firstIndex { document in
            guard let f = frame(document) else { return false }
            return x < f.x + f.w * 0.5
        } ?? remaining.count
        let gap = EditorTabPolicy.dragDestination(proposed, in: remaining, isPinned: isPinned)
        let caretX: Float
        if gap < remaining.count, let f = frame(remaining[gap]) {
            caretX = f.x - 2
        } else if let last = remaining.last, let f = frame(last) {
            caretX = f.x + f.w + 2
        } else {
            caretX = strip.x + 4
        }
        return TabDropTarget(paneID: pane.id, gap: gap, caretX: caretX)
    }

    private static func contains(_ f: CanvasFrame, x: Float, y: Float) -> Bool {
        x >= f.x && x < f.x + f.w && y >= f.y && y < f.y + f.h
    }

    private func drop(_ drag: TabDrag, on target: TabDropTarget) {
        let id = drag.documentID
        if let side = target.side {
            splitOff(id, from: drag.sourcePaneID, beside: target.paneID, on: side)
        } else if target.paneID == drag.sourcePaneID {
            if let gap = target.gap { reorderTab(id: id, to: gap) }
        } else {
            moveTab(id, from: drag.sourcePaneID, to: target.paneID, at: target.gap)
        }
    }

    /// The tab leaves `source` for `target`, at `gap` or after its last, in
    /// front there; a tab `target` already had for the file moves to `gap`.
    func moveTab(_ id: Int, from source: Int, to target: Int, at gap: Int? = nil) {
        guard isSplit, source != target, let from = pane(source), let to = pane(target) else { return }
        stashPosition()
        var order = to.tabIDs.filter { $0 != id }
        order.insert(id, at: min(gap ?? order.count, order.count))
        to.tabIDs = order
        to.activeID = id
        let left = leave(from, id)
        if let position = documents.first(where: { $0.id == id })?.position {
            to.controller.restore(position)
        }
        if left { closePane(from.id) }
        focusPane(to.id)
        load(id)
    }

    /// A new pane on `side` of `target`, with the tab in it, focused.
    func splitOff(_ id: Int, from source: Int, beside target: Int, on side: PaneSide) {
        guard let from = pane(source), pane(target) != nil else { return }
        stashPosition()
        if !isSplit {
            from.tabIDs = documents.map(\.id)
            from.activeID = active.id
        }
        let pane = EditorPane(id: nextPaneID, tabIDs: [id], activeID: id)
        let splitID = nextPaneID + 1
        nextPaneID += 2
        panes.append(pane)
        let axis: PaneAxis = side == .left || side == .right ? .columns : .rows
        paneLayout = paneLayout.splitting(target, axis: axis, newPane: pane.id, splitID: splitID,
                                          leading: side == .left || side == .top)
        paneFractions[splitID] = 0.5
        if let position = documents.first(where: { $0.id == id })?.position {
            pane.controller.restore(position)
        }
        if leave(from, id) { closePane(from.id) }
        focusPane(pane.id)
        load(id)
    }

    /// Takes the tab for `id` out of `pane`; the one to its left comes to
    /// the front if it was. True when that was the pane's last tab.
    private func leave(_ pane: EditorPane, _ id: Int) -> Bool {
        guard let at = pane.tabIDs.firstIndex(of: id) else { return false }
        pane.tabIDs.remove(at: at)
        guard !pane.tabIDs.isEmpty else { return true }
        if pane.activeID == id {
            pane.activeID = pane.tabIDs[max(0, at - 1)]
            // Never in front before, it may never have been read: a tab is
            // loaded when it is first shown.
            load(pane.activeID)
        }
        return false
    }

    private func load(_ id: Int) {
        if let index = documents.firstIndex(where: { $0.id == id }) { loadIfNeeded(index) }
    }
}
