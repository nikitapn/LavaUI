/// Which rows of a list are selected, as a file list selects them: a click
/// selects one row, Ctrl+click adds or takes away one, Shift+click (and
/// Shift with the arrows) selects the run from the anchor to the row, and
/// Ctrl+Shift adds that run to what was already selected.
///
/// Rows are named by id and ordered by the list they are in, which is passed
/// to each call rather than kept: the list changes under the selection (a
/// file staged moves to the other group), and ids that are gone simply stop
/// counting.
public struct ListSelection: Equatable, Sendable {
    /// The selected rows.
    public private(set) var ids: Set<String> = []
    /// Where a Shift range starts: the last row clicked without Shift.
    public private(set) var anchor: String?
    /// The row the keyboard is on — the last one clicked or reached.
    public private(set) var focus: String?

    public init() {}

    /// How a click was modified.
    public enum Extend: Sendable {
        case none
        /// Ctrl: one row in or out, the rest kept.
        case toggle
        /// Shift: the run from the anchor, replacing the rest.
        case range
        /// Ctrl+Shift: the run from the anchor, added to the rest.
        case addRange
    }

    /// Just `id`, which also becomes the anchor.
    public mutating func select(_ id: String?) {
        ids = id.map { [$0] } ?? []
        anchor = id
        focus = id
    }

    public mutating func click(_ id: String, extend: Extend, order: [String]) {
        switch extend {
        case .none:
            select(id)
        case .toggle:
            if ids.remove(id) == nil { ids.insert(id) }
            anchor = id
            focus = id
        case .range, .addRange:
            let run = Self.run(from: anchor ?? id, to: id, in: order)
            ids = extend == .addRange ? ids.union(run) : Set(run)
            if anchor == nil { anchor = id }
            focus = id
        }
    }

    /// Shift with an arrow key: the keyboard moves to `id` and the selection
    /// is the run back to the anchor.
    public mutating func extend(to id: String, order: [String]) {
        click(id, extend: .range, order: order)
    }

    /// What a right click acts on: everything selected when it lands on a
    /// selected row, else that row alone — which is then selected, as a
    /// right click selects in any file list. In list order.
    public mutating func contextTargets(_ id: String, order: [String]) -> [String] {
        if !ids.contains(id) { select(id) }
        focus = id
        return selected(in: order)
    }

    /// The selected rows that are still in `order`, in its order.
    public func selected(in order: [String]) -> [String] {
        order.filter(ids.contains)
    }

    public func contains(_ id: String) -> Bool { ids.contains(id) }

    /// The rows from `from` to `to` inclusive, either way round. A row no
    /// longer in the list is a run of just the other end.
    static func run(from: String, to: String, in order: [String]) -> [String] {
        guard let a = order.firstIndex(of: from), let b = order.firstIndex(of: to) else {
            return order.contains(to) ? [to] : []
        }
        return Array(order[min(a, b)...max(a, b)])
    }
}
