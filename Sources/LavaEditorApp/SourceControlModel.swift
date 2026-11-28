import Foundation
import LavaExplorerCore
import LavaGitCore
import LavaProjectCore
import LavaUI
import Observation

/// What the Source Control panel holds between frames: the message being
/// written, what is running, what went wrong, and which row the pointer is on.
/// The list itself is not kept — it is `ProjectSession.changes`, regrouped
/// whenever the body is built.
@Observable
final class SourceControlModel {
    var message = ""
    /// A git command is running. One at a time: a stage racing a commit
    /// would commit whichever happened to land first.
    var busy = false
    var error: String?
    /// The last commit made from here, shown until the next action.
    var committed: String?
    var collapsed: Set<SourceControlList.Group> = []
    /// Asked before it happens: discarding is the one action here that loses
    /// work. Empty when nothing is being asked.
    var pendingDiscard: [SourceControlList.Item] = []
    var hovered: String?
    /// The rows selected — Ctrl and Shift add to it (`ListSelection`).
    var selection = ListSelection()
    /// The row last clicked or reached. Its buttons stay up as VS Code keeps
    /// them on the selected row — the pointer can then leave it, and a click
    /// that opened a diff leaves the stage / discard buttons where the user
    /// is looking. Setting it selects that row alone.
    var selected: String? {
        get { selection.focus }
        set { selection.select(newValue) }
    }
    /// The right-click menu on the changes, while it is open.
    var menu: SourceControlMenu.Anchor?
    /// The right-click menu on COMMITS, while it is open.
    var commitMenu: CommitMenu.Anchor?
    /// Whether the list, or the message box, holds the keyboard — set to
    /// move it between the two (Down from the message, Up from the top row).
    var listFocused = false
    var messageFocused = false
    @ObservationIgnored let scroll = ScrollPosition()
    /// The list's visible height, from layout: what a page is.
    @ObservationIgnored var viewportHeight: Float = 0

    // MARK: COMMITS

    var commitsCollapsed = false
    /// The changes list's share of the panel while COMMITS is open.
    var commitsFraction: Float = 0.45
    /// Commits opened to show their files, by id.
    var expandedCommits: Set<String> = []
    /// What each opened commit changed, read once on a worker.
    var commitChanges: [String: GitCommitChanges] = [:]
    /// The commit or file row last clicked: `oid`, or `oid` + newline + path.
    var selectedCommitRow: String? {
        get { commitSelection.focus }
        set { commitSelection.select(newValue) }
    }
    /// The COMMITS rows selected, with Ctrl and Shift as in the changes.
    var commitSelection = ListSelection()
    @ObservationIgnored let commitScroll = ScrollPosition()
    /// The card a COMMITS row shows when the pointer rests on it.
    let commitHover = CommitHover()
}

/// The panel's actions. Every git call runs on a worker — a commit runs the
/// repository's hooks, which can take seconds — and reports back through
/// `MainQueue`.
extension EditorSession {
    func stage(_ items: [SourceControlList.Item]) {
        let paths = items.flatMap(\.paths)
        runGit { try $0.stage(paths) }
    }

    func unstage(_ items: [SourceControlList.Item]) {
        let paths = items.flatMap(\.paths)
        runGit { try $0.unstage(paths) }
    }

    /// Asks first; `confirmDiscard` does it. Only unstaged changes can be
    /// discarded, so the others among `items` are left out.
    func requestDiscard(_ items: [SourceControlList.Item]) {
        let discardable = items.filter { $0.group == .changes }
        guard !discardable.isEmpty else { return }
        project?.sourceControl.pendingDiscard = discardable
    }

    /// Puts edited files back as the index has them, or — for files git does
    /// not track — moves them to the Trash rather than deleting them, so that
    /// a wrong click can still be undone from the file manager.
    func confirmDiscard() {
        guard let project, let repository = project.repository else { return }
        let items = project.sourceControl.pendingDiscard
        guard !items.isEmpty else { return }
        project.sourceControl.pendingDiscard = []
        for item in items where item.isUntracked {
            let url = repository.root.appendingPathComponent(item.path)
            do {
                try TrashCan().trash(url.path)
            } catch {
                project.sourceControl.error = "Could not move \(item.name) to the Trash: \(error.localizedDescription)"
                project.refreshStatus()
                return
            }
            closeUntouched(url)
        }
        let tracked = items.filter { !$0.isUntracked }
        guard !tracked.isEmpty else {
            project.refreshStatus()
            return
        }
        let urls = tracked.map { repository.root.appendingPathComponent($0.path) }
        let paths = tracked.map(\.path)
        runGit(then: { [weak self] in urls.forEach { self?.reloadUntouched($0) } }) {
            try $0.discard(paths)
        }
    }

    /// Puts `items` aside in a stash, as `git stash push -u -- <paths>`:
    /// staged and unstaged halves alike, and nothing else.
    func stash(_ items: [SourceControlList.Item]) {
        guard let root = project?.repository?.root else { return }
        let paths = Array(Set(items.flatMap(\.paths))).sorted()
        guard !paths.isEmpty else { return }
        let urls = paths.map { root.appendingPathComponent($0) }
        let count = Set(items.map(\.path)).count
        runGit(then: { [weak self] in
            urls.forEach { self?.reloadUntouched($0) }
            self?.notice = "Stashed \(count == 1 ? "1 file" : "\(count) files") — Git → Pop Stash brings them back"
        }) {
            try $0.stash(paths)
        }
    }

    /// The newest stash back, and dropped: `git stash pop --index`.
    func popStash() {
        guard let project else { return }
        let open = documents.compactMap { $0.isModified ? nil : $0.url }.filter(project.contains)
        runGit(then: { [weak self] in open.forEach { self?.reloadUntouched($0) } }) {
            guard try $0.stashCount() > 0 else {
                throw GitError.failed(command: "stash pop", message: "There is no stash to pop.")
            }
            try $0.popStash()
            return nil
        }
    }

    /// `items`' changes as one patch on the clipboard — the staged halves
    /// against HEAD, then the unstaged ones against the index, as
    /// `git diff --cached` and `git diff` would print them.
    func copyPatch(_ items: [SourceControlList.Item]) {
        guard let repository = project?.repository else { return }
        let staged = items.filter { $0.group == .staged }.flatMap(\.paths)
        let unstaged = items.filter { $0.group != .staged }.flatMap(\.paths)
        let owner = SessionRef(session: self)
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result { try repository.patch(staged, staged: true) + repository.patch(unstaged, staged: false) }
            MainQueue.async {
                switch result {
                case .success(let patch) where patch.isEmpty:
                    owner.session.notice = "There is no text change to copy."
                case .success(let patch):
                    ClipboardBridge.write(patch)
                    owner.session.notice = "Copied the patch"
                case .failure(let error):
                    owner.session.notice = "git: \(error)"
                }
            }
        }
    }

    /// Commits what is staged, or everything when nothing is.
    func commit() {
        guard let project else { return }
        let model = project.sourceControl
        let message = model.message.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !message.isEmpty else {
            model.error = "Write a commit message first."
            return
        }
        let list = SourceControlList(project.changes)
        guard list.conflicts.isEmpty else {
            model.error = "Resolve the merge conflicts before committing."
            return
        }
        guard !list.isClean else {
            model.error = "There is nothing to commit."
            return
        }
        // Unsaved edits would not be in the commit, and the user is looking
        // at them; saying so beats a commit of the files as they were.
        if documents.contains(where: { $0.isModified && $0.url.map(project.contains) == true }) {
            model.error = "Save your changes first — unsaved edits are not in a commit."
            return
        }
        let all = list.staged.isEmpty
        runGit(then: { model.message = "" }, report: true) {
            try $0.commit(message: message, all: all)
        }
    }

    /// Runs `work` against the repository on a worker, then refreshes the
    /// status. `report` shows what `work` returned as the last commit.
    private func runGit(
        then done: (() -> Void)? = nil, report: Bool = false,
        _ work: @escaping @Sendable (GitRepository) throws -> Any?
    ) {
        guard let project, let repository = project.repository else { return }
        let model = project.sourceControl
        guard !model.busy else { return }
        model.busy = true
        model.error = nil
        model.committed = nil
        let owner = ProjectRef(project: project)
        let finish = SendableBox(done)
        DispatchQueue.global(qos: .userInitiated).async {
            var failure: String?
            var result: String?
            do {
                result = try work(repository) as? String
            } catch {
                failure = "\(error)"
            }
            let failed = failure, summary = result
            MainQueue.async {
                let project = owner.project
                let model = project.sourceControl
                model.busy = false
                if let failed {
                    model.error = failed
                } else {
                    if report { model.committed = summary }
                    finish.value?()
                }
                project.refreshStatus()
            }
        }
    }

    /// A document showing a file whose contents were just put back: reloaded
    /// if it has no edits of its own, so the editor is not left showing what
    /// was discarded.
    private func reloadUntouched(_ url: URL) {
        let target = url.standardizedFileURL
        for index in documents.indices
        where documents[index].url?.standardizedFileURL == target && !documents[index].isModified {
            if documents[index].isLoaded { _ = documents[index].load() }
            refreshBaseline(index)
            if index == activeIndex { controller.restore(documents[index].position ?? .start) }
        }
    }

    /// A tab on a file that was just moved to the Trash: closed, unless it has
    /// edits — those are the user's, and saving them brings the file back.
    private func closeUntouched(_ url: URL) {
        let target = url.standardizedFileURL
        if let index = documents.firstIndex(where: {
            $0.url?.standardizedFileURL == target && !$0.isModified
        }) {
            close(index)
        }
    }
}

extension ProjectSession {
    /// Whether `url` is inside this project's folder.
    func contains(_ url: URL) -> Bool { tree.path(of: url) != nil }
}

/// A closure carried to a worker and back, only called on the main thread.
struct SendableBox<T>: @unchecked Sendable {
    let value: T
    init(_ value: T) { self.value = value }
}

/// The COMMITS list: opening a commit, and a file of one in the diff view.
extension EditorSession {
    /// Opens or closes `oid`'s list of files, reading it the first time.
    func toggleCommit(_ oid: String) {
        guard let project, let repository = project.repository else { return }
        let model = project.sourceControl
        model.selectedCommitRow = oid
        if model.expandedCommits.remove(oid) != nil { return }
        model.expandedCommits.insert(oid)
        guard model.commitChanges[oid] == nil else { return }
        let owner = SessionRef(session: self)
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result { try repository.changes(in: oid) }
            MainQueue.async {
                guard let model = owner.session.project?.sourceControl else { return }
                switch result {
                case .success(let changes): model.commitChanges[oid] = changes
                case .failure(let error):
                    model.expandedCommits.remove(oid)
                    owner.session.notice = "git: \(error)"
                }
            }
        }
    }

    /// `path` as `revision` has it, in a read-only tab — "HEAD · a.txt" —
    /// or the tab already showing it. `label` is what the tab calls the
    /// revision: "HEAD", a commit's short hash.
    func openRevision(_ path: String, at revision: GitRepository.Revision, label: String, key: String) {
        guard let repository = project?.repository else { return }
        let optionID = "revision:" + key + ":" + path
        if let existing = documents.firstIndex(where: { $0.preview?.optionID == optionID }) {
            activate(existing)
            return
        }
        let url = repository.root.appendingPathComponent(path)
        let text: String
        do {
            switch try repository.contents(of: url, at: revision) {
            case .text(let found): text = found
            case .absent:
                notice = "\(path) is not in \(label)."
                return
            case .binary:
                notice = "\(path) is not text."
                return
            }
        } catch {
            notice = "git: \(error)"
            return
        }
        if visibleDiff != nil { closeDiff() }
        stashPosition()
        let preview = DocumentPreview(revision: RevisionText(text: text, url: url), label: label, key: key + ":" + path)
        documents.append(EditorDocument(id: takeID(), url: nil, text: "", preview: preview))
        activate(documents.count - 1)
    }

    /// `file` as `oid` left it, against its first parent, read-only in the
    /// diff view — what a click on a commit's file shows.
    func compareCommitFile(_ oid: String, changes: GitCommitChanges, file: GitCommitFile) {
        guard let project, let repository = project.repository else { return }
        project.sourceControl.selectedCommitRow = oid + "\n" + file.path
        func read(_ path: String, at commit: String) throws -> String? {
            switch try repository.contents(of: repository.root.appendingPathComponent(path), at: .commit(commit)) {
            case .text(let text): return text
            case .absent: return ""
            case .binary: return nil
            }
        }
        let short = String(oid.prefix(8))
        let before = file.oldPath ?? file.path
        let old: String?, new: String?
        do {
            if file.change == .added || changes.parent == nil {
                old = ""
            } else {
                old = try read(before, at: changes.parent!)
            }
            new = file.change == .deleted ? "" : try read(file.path, at: oid)
        } catch {
            notice = "git: \(error)"
            return
        }
        guard let old, let new else {
            notice = "\(file.path) is not text, so there is nothing to show line by line."
            return
        }
        let parentTitle = changes.parent.map { String($0.prefix(8)) } ?? "nothing"
        showCommitDiff(DiffModel(
            old: old, new: new,
            oldTitle: file.change == .added ? "Added in \(short)" : "\(parentTitle) · \(before)",
            newTitle: file.change == .deleted ? "Deleted in \(short)" : "\(short) · \(file.path)",
            highlighter: Language.of(URL(fileURLWithPath: file.path)).highlighter,
            documentID: nil, isEditable: false,
            url: repository.root.appendingPathComponent(file.path)
        ))
    }
}

/// When a COMMITS row shows its card, and where.
///
/// After the pointer has rested on the row for `delay` — long, on purpose:
/// passing over the list on the way somewhere else must not throw cards at
/// it. Then the card stays while the pointer is on the row or in the card,
/// and closes `grace` after it is in neither, which is the time crossing
/// from one to the other takes.
/// Used on the frame loop only; the overlay's placement, which must be
/// `@Sendable`, reads it there.
@Observable
final class CommitHover: @unchecked Sendable {
    static let delay: Double = 1.5
    static let grace: Double = 0.15

    struct Shown: Equatable {
        let oid: String
        /// Where the pointer was when it opened: what the card sits beside.
        let point: CGPoint
    }

    var shown: Shown?
    /// The open card's text, for selecting and copying in it.
    let editor = EditorController()
    @ObservationIgnored private var hovered: String?
    @ObservationIgnored private var overCard = false
    @ObservationIgnored private var deadline: Double?

    /// The pointer went onto `oid`'s row, or off it.
    func row(_ oid: String, inside: Bool) {
        if inside {
            hovered = oid
            if let shown, shown.oid != oid { self.shown = nil }
        } else if hovered == oid {
            hovered = nil
        }
        reschedule()
    }

    func card(_ inside: Bool) {
        guard shown != nil else { return }
        overCard = inside
        reschedule()
    }

    func dismiss() {
        shown = nil
        hovered = nil
        overCard = false
        deadline = nil
    }

    private func reschedule() {
        deadline = nil
        let delay: Double
        if shown == nil {
            guard hovered != nil else { return }
            delay = Self.delay
        } else {
            guard hovered == nil, !overCard else { return }
            delay = Self.grace
        }
        deadline = FrameScheduler.now() + delay
        // A deadline is the event here, so it has to be a frame, not a wake:
        // nothing else draws while the pointer rests.
        FrameScheduler.requestRedraw(in: delay)
    }

    /// Once a frame while the panel is drawn: opens or closes the card when
    /// its deadline has passed.
    func tick() {
        guard let deadline else { return }
        let remaining = deadline - FrameScheduler.now()
        if remaining > 0 {
            FrameScheduler.requestRedraw(in: remaining)
            return
        }
        self.deadline = nil
        let hovered = self.hovered
        let point = PointerState.window
        // After the frame: `shown` is observed, and this runs during paint.
        FrameTasks.after { [weak self] in
            guard let self else { return }
            if self.shown == nil, let hovered {
                self.shown = Shown(oid: hovered, point: CGPoint(x: CGFloat(point.x), y: CGFloat(point.y)))
            } else if self.shown != nil, self.hovered == nil, !self.overCard {
                self.shown = nil
            }
        }
    }
}
