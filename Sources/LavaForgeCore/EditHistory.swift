/// Undo and redo as whole states, not commands.
///
/// The editor's authored scene is a value, and a copy of it shares storage
/// until it is written to, so keeping the state from before each edit costs
/// little. A command per edit would need an inverse for every edit, written
/// and kept right as edits are added; a snapshot is right for any edit,
/// including ones made later (the agent server's, an import's).
public struct EditHistory<State: Equatable> {
    public struct Step {
        /// What undoing (or redoing) this step returns to.
        public var state: State
        /// What the step did, for the menu: "Move Cube".
        public var label: String
        /// Edits with the same key, close together, are one step.
        var key: String?
        var time: Double
    }

    public private(set) var undoSteps: [Step] = []
    public private(set) var redoSteps: [Step] = []
    /// The oldest steps are forgotten past this many.
    public let limit: Int

    public init(limit: Int = 200) {
        self.limit = limit
    }

    public var undoLabel: String? { undoSteps.last?.label }
    public var redoLabel: String? { redoSteps.last?.label }

    /// An edit took `before` to `after`. Nothing is kept when it changed
    /// nothing. An edit with the same `key` as the last step, within
    /// `window` seconds of the last edit joined to it, becomes part of that
    /// step: a slider sends a value every frame while it is dragged, and
    /// undo should take the whole drag back. A joined edit that lands back
    /// on where its step started removes the step.
    public mutating func record(
        before: State, after: State, label: String,
        key: String? = nil, window: Double = 1, now: Double
    ) {
        guard before != after else { return }
        redoSteps.removeAll()
        if let key, let last = undoSteps.last, last.key == key, now - last.time <= window {
            if last.state == after {
                undoSteps.removeLast()
            } else {
                undoSteps[undoSteps.count - 1].time = now
            }
            return
        }
        undoSteps.append(Step(state: before, label: label, key: key, time: now))
        if undoSteps.count > limit { undoSteps.removeFirst(undoSteps.count - limit) }
    }

    /// The state to go back to, from `current`; nil with nothing to undo.
    public mutating func undo(from current: State) -> State? {
        guard let step = undoSteps.popLast() else { return nil }
        // The step now on top ended before the one undone: an edit after the
        // undo starts its own, even with the same key.
        if !undoSteps.isEmpty { undoSteps[undoSteps.count - 1].key = nil }
        redoSteps.append(Step(state: current, label: step.label, key: nil, time: 0))
        return step.state
    }

    /// The state to go forward to, from `current`; nil with nothing to redo.
    public mutating func redo(from current: State) -> State? {
        guard let step = redoSteps.popLast() else { return nil }
        undoSteps.append(Step(state: current, label: step.label, key: nil, time: 0))
        return step.state
    }

    /// Forgets everything: a new or loaded scene starts its own history.
    public mutating func clear() {
        undoSteps.removeAll()
        redoSteps.removeAll()
    }
}
