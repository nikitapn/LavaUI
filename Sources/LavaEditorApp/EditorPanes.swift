import LavaUI
import Observation

/// One editor pane of a split window: its own tab strip, the tab in front
/// of it, and the editor that shows it. Documents are the window's
/// (`EditorSession.documents`) and a pane only lists which of them it has
/// tabs for, so a file in two panes is one buffer — one text, one undo
/// history — with a caret and a scroll per pane, as Vim's windows on one
/// buffer are.
@Observable
final class EditorPane: Identifiable {
    let id: Int
    /// Ids of the documents this pane has tabs for, in tab order.
    var tabIDs: [Int]
    /// The document in front in this pane.
    var activeID: Int
    @ObservationIgnored let controller: EditorController
    @ObservationIgnored let tabScroll = ScrollPosition()

    init(id: Int, tabIDs: [Int], activeID: Int, controller: EditorController = EditorController()) {
        self.id = id
        self.tabIDs = tabIDs
        self.activeID = activeID
        self.controller = controller
    }
}

/// Which way a split divides its space.
enum PaneAxis: Equatable {
    /// Side by side: `:vsplit`, `Ctrl+W v`.
    case columns
    /// One above the other: `:split`, `Ctrl+W s`.
    case rows
}

/// How the panes are arranged: a pane, or two arrangements split along an
/// axis. Binary, as each `Ctrl+W s` / `v` divides the pane it was pressed
/// in. A split's id names its divider position in
/// `EditorSession.paneFractions`.
indirect enum PaneLayout: Equatable {
    case pane(Int)
    case split(id: Int, axis: PaneAxis, first: PaneLayout, second: PaneLayout)

    /// Pane ids in reading order: left to right, top to bottom.
    var paneIDs: [Int] {
        switch self {
        case .pane(let id): return [id]
        case .split(_, _, let first, let second): return first.paneIDs + second.paneIDs
        }
    }

    /// `pane` divided in two along `axis`, the new pane `newPane` after it
    /// — or before it, `leading`, as a tab dropped on a pane's left or top
    /// edge puts it.
    func splitting(_ pane: Int, axis: PaneAxis, newPane: Int, splitID: Int, leading: Bool = false) -> PaneLayout {
        switch self {
        case .pane(let id) where id == pane:
            return .split(id: splitID, axis: axis,
                          first: .pane(leading ? newPane : id), second: .pane(leading ? id : newPane))
        case .pane:
            return self
        case .split(let id, let ax, let first, let second):
            return .split(id: id, axis: ax,
                          first: first.splitting(pane, axis: axis, newPane: newPane, splitID: splitID, leading: leading),
                          second: second.splitting(pane, axis: axis, newPane: newPane, splitID: splitID, leading: leading))
        }
    }

    /// Without `pane`: its sibling takes the split's place. Nil when `pane`
    /// was all there was.
    func removing(_ pane: Int) -> PaneLayout? {
        switch self {
        case .pane(let id): return id == pane ? nil : self
        case .split(let id, let axis, let first, let second):
            guard let a = first.removing(pane) else { return second }
            guard let b = second.removing(pane) else { return first }
            return .split(id: id, axis: axis, first: a, second: b)
        }
    }
}

/// Directions for `Ctrl+W h j k l`.
enum PaneDirection {
    case left, down, up, right

    /// The pane in this direction from `from`, by where the panes were laid
    /// out last: the nearest whose span overlaps `from`'s across the
    /// direction of travel, preferring the one level with its middle, and
    /// between two as level, the one `recent` ranks first (focused last).
    func neighbor(of from: CanvasFrame, among frames: [(id: Int, frame: CanvasFrame)],
                  recent: [Int] = []) -> Int? {
        func rank(_ id: Int) -> Int { recent.firstIndex(of: id) ?? Int.max }
        let midX = from.x + from.w / 2, midY = from.y + from.h / 2
        var best: (id: Int, distance: Float, offset: Float)?
        for (id, f) in frames {
            let distance: Float
            let offset: Float
            switch self {
            case .left:
                guard f.x + f.w <= from.x + 1, f.y < from.y + from.h, f.y + f.h > from.y else { continue }
                distance = from.x - (f.x + f.w)
                offset = abs(f.y + f.h / 2 - midY)
            case .right:
                guard f.x >= from.x + from.w - 1, f.y < from.y + from.h, f.y + f.h > from.y else { continue }
                distance = f.x - (from.x + from.w)
                offset = abs(f.y + f.h / 2 - midY)
            case .up:
                guard f.y + f.h <= from.y + 1, f.x < from.x + from.w, f.x + f.w > from.x else { continue }
                distance = from.y - (f.y + f.h)
                offset = abs(f.x + f.w / 2 - midX)
            case .down:
                guard f.y >= from.y + from.h - 1, f.x < from.x + from.w, f.x + f.w > from.x else { continue }
                distance = f.y - (from.y + from.h)
                offset = abs(f.x + f.w / 2 - midX)
            }
            let better = best.map { b -> Bool in
                if distance < b.distance - 0.5 { return true }
                guard abs(distance - b.distance) <= 0.5 else { return false }
                if offset < b.offset - 0.5 { return true }
                return abs(offset - b.offset) <= 0.5 && rank(id) < rank(b.id)
            } ?? true
            if better {
                best = (id, distance, offset)
            }
        }
        return best?.id
    }
}
