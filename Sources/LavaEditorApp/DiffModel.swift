import Foundation
import LavaDiffCore
import LavaText
import LavaUI
import Observation

/// One open comparison: the old text, the new one, what differs, and what
/// two editors side by side need to show it.
///
/// The new side is often the document itself, edited in place: then every
/// edit re-diffs (debounced by the session) and the blank rows, fills and
/// changed words follow. The old side never changes.
@Observable
final class DiffModel {
    /// What the old side is: "HEAD", a path.
    let oldTitle: String
    /// What the new side is: "Working tree", a path.
    let newTitle: String
    /// Title shown in the tab strip (e.g. `OrgFile.swift (Working Tree)`).
    let tabTitle: String
    /// Stable identity for reusing an already-open diff tab.
    let tabKey: String?
    /// The source document id when opened from an existing tab (optional).
    let documentID: Int?
    /// Whether the new side is editable.
    let isEditable: Bool
    /// The file compared (used for icon, language, saving, and reloading).
    let url: URL?

    private(set) var oldText: String

    /// What the comparison is between, which says what its per-change
    /// buttons can do. Only git's two halves of a working change have them:
    /// a working-tree change can be reverted in the file or staged, a staged
    /// one unstaged. HEAD against the buffer, two files, a commit and an
    /// assistant's proposal have none.
    enum Sides: Equatable {
        case other
        /// The index against the working file at `path`, in the repository.
        case workingTree(path: String)
        /// HEAD against the index at `path`.
        case staged(path: String)
    }

    var sides: Sides = .other
    /// The new side as last diffed. For an editable diff the editor shows the
    /// document's own text, which may be a pause ahead of this.
    private(set) var newText: String
    private(set) var diff: TextDiff
    private(set) var alignment: DiffAlignment

    /// Set when the new side is an inline chat's proposal rather than a
    /// file: the toolbar offers Accept and Reject instead of Done.
    @ObservationIgnored let proposalAccept: (() -> Void)?
    @ObservationIgnored let highlighter: SyntaxHighlighter
    /// Both editors scroll as one.
    @ObservationIgnored let scrollLink = EditorScrollLink()
    @ObservationIgnored let oldController = EditorController()
    /// The new side's editor, for Next / Previous.
    @ObservationIgnored let newController = EditorController()
    /// The hunk last navigated to.
    @ObservationIgnored var currentHunk: Int?

    init(
        old: String, new: String, oldTitle: String, newTitle: String,
        tabTitle: String? = nil, tabKey: String? = nil,
        highlighter: SyntaxHighlighter, documentID: Int?, isEditable: Bool, url: URL? = nil,
        proposalAccept: (() -> Void)? = nil
    ) {
        self.url = url
        self.proposalAccept = proposalAccept
        self.oldTitle = oldTitle
        self.newTitle = newTitle
        self.tabTitle = tabTitle ?? url?.lastPathComponent ?? newTitle
        self.tabKey = tabKey
        self.documentID = documentID
        self.isEditable = isEditable && (documentID != nil || url != nil)
        self.highlighter = highlighter
        oldText = old
        newText = new
        let diff = TextDiff(old: old, new: new)
        self.diff = diff
        alignment = DiffAlignment(diff)
    }

    /// How long the last re-diff took. Under a frame's share, the session
    /// re-diffs in the keystroke's own frame; over it, after typing pauses.
    @ObservationIgnored private(set) var lastUpdateSeconds: Double = 0

    /// Re-diffs against a new old side — the index, after one change of
    /// the file was staged from here.
    func update(old text: String) {
        guard text != oldText else { return }
        oldText = text
        diff = TextDiff(old: text, new: newText)
        alignment = DiffAlignment(diff)
        if let current = currentHunk, current >= diff.hunks.count { currentHunk = nil }
    }

    /// Re-diffs against an edited new side.
    func update(new text: String) {
        guard text != newText else { return }
        let start = DispatchTime.now().uptimeNanoseconds
        newText = text
        diff = TextDiff(old: oldText, new: text)
        alignment = DiffAlignment(diff)
        if let current = currentHunk, current >= diff.hunks.count { currentHunk = nil }
        lastUpdateSeconds = Double(DispatchTime.now().uptimeNanoseconds - start) / 1e9
    }

    // MARK: - Navigation

    /// The next (or previous) hunk after the current one, wrapping round,
    /// made current. Nil when nothing differs.
    /// Where a change's block starts, in rows of the aligned sides: its
    /// first line on the new side, below every blank row above it. A blank
    /// row is placed at the end of the shorter half of a change, so the
    /// block's own does not count.
    func topSlot(of hunk: DiffHunk) -> Int {
        hunk.new.lowerBound + alignment.new.gaps.reduce(0) { $1.line < hunk.new.lowerBound ? $0 + $1.rows : $0 }
    }

    func step(forward: Bool) -> DiffHunk? {
        let count = diff.hunks.count
        guard count > 0 else { return nil }
        let next: Int
        if let current = currentHunk {
            next = ((forward ? current + 1 : current - 1) % count + count) % count
        } else {
            next = forward ? 0 : count - 1
        }
        currentHunk = next
        return diff.hunks[next]
    }
}
