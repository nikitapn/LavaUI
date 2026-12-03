import Foundation
import LavaDiffCore
import LavaGitCore
import LavaProjectCore
import LavaUI

/// Comparisons: the document in front against what git has, or one file
/// against another.
extension EditorSession {
    /// The comparison to draw in place of the editor, if it belongs to the
    /// document in front.
    var visibleDiff: DiffModel? {
        guard let diff, diff.documentID == nil || diff.documentID == active.id else { return nil }
        return diff
    }

    /// Compares the buffer in front — unsaved edits included — with the file
    /// as it was in the last commit.
    ///
    /// Blocking: two `git` processes, a few milliseconds each. Fine on a
    /// menu command; not something to run per keystroke.
    func compareWithHEAD() {
        if visibleDiff != nil {
            closeDiff()
            return
        }
        reloadIfChangedOnDisk(activeIndex)
        let document = active
        guard let url = document.url else {
            notice = "Save the file first: an untitled buffer has no history to compare with."
            return
        }
        guard let repository = git.repository(containing: url) else {
            notice = "\(document.name) is not in a git repository."
            return
        }
        let headText: String
        let oldTitle: String
        let path = repository.relativePath(of: url) ?? document.name
        do {
            switch try repository.contents(of: url, at: .head) {
            case .text(let text):
                headText = text
                oldTitle = "HEAD · \(path)"
            case .absent:
                // A new file: everything in it is an addition, which is what
                // the comparison should say rather than refusing.
                headText = ""
                oldTitle = "HEAD · not tracked"
            case .binary:
                notice = "\(document.name) is not text at HEAD, so there is nothing to show line by line."
                return
            }
        } catch {
            notice = "git: \(error)"
            return
        }
        // The comparison just asked git anyway: let the gutter catch up with
        // a commit made since the file was opened.
        refreshBaseline(activeIndex)
        let newTitle = document.isModified ? "Editor · \(path) (unsaved)" : "Working tree · \(path)"
        show(DiffModel(
            old: headText, new: document.text, oldTitle: oldTitle, newTitle: newTitle,
            highlighter: document.language.highlighter, documentID: document.id, isEditable: true
        ))
    }

    /// Opens `new` (if it is not already) and compares `old` with it.
    func compare(_ old: URL, with new: URL) {
        let oldText: String
        do {
            guard let text = String(data: try files.read(old), encoding: .utf8) else {
                notice = "\(old.lastPathComponent) is not valid UTF-8, so there is nothing to compare."
                return
            }
            oldText = text
        } catch {
            notice = "Could not read \(old.path): \(error.localizedDescription)"
            return
        }
        open([new])
        reloadIfChangedOnDisk(activeIndex)
        let document = active
        guard document.url?.standardizedFileURL == new.standardizedFileURL, document.isLoaded else {
            return
        }
        show(DiffModel(
            old: oldText, new: document.text, oldTitle: Self.title(old), newTitle: Self.title(new),
            highlighter: document.language.highlighter, documentID: document.id, isEditable: true
        ))
    }

    /// The name first, then where it is: a title is cut at its right edge,
    /// and two long paths that share a prefix would otherwise both show only
    /// the part they have in common.
    private static func title(_ url: URL) -> String {
        "\(url.lastPathComponent) · \(url.deletingLastPathComponent().path)"
    }

    /// The diff a Source Control row opens, as VS Code shows it: for a
    /// change, what is staged (the index) against the working file; for a
    /// staged change, the last commit against what is staged. The working
    /// side is the open buffer when the file has a tab — what the user is
    /// looking at — and the file on disk otherwise.
    func compareChange(_ item: SourceControlList.Item) {
        guard let project, let repository = project.repository else { return }
        let url = repository.root.appendingPathComponent(item.path)
        func read(_ revision: GitRepository.Revision, _ path: String) throws -> String? {
            let file = repository.root.appendingPathComponent(path)
            switch try repository.contents(of: file, at: revision) {
            case .text(let text): return text
            case .absent: return ""
            case .binary: return nil
            }
        }
        let old: String?, new: String?
        let oldTitle: String, newTitle: String
        do {
            if item.group == .staged {
                old = try read(.head, item.originalPath ?? item.path)
                new = try read(.index, item.path)
                oldTitle = "HEAD · \(item.originalPath ?? item.path)"
                newTitle = "Staged · \(item.path)"
            } else {
                old = item.isUntracked ? "" : try read(.index, item.path)
                if item.change == .deleted {
                    new = ""
                } else if let openIndex = documents.firstIndex(where: {
                    $0.url?.standardizedFileURL == url.standardizedFileURL && $0.isLoaded
                }) {
                    reloadIfChangedOnDisk(openIndex)
                    new = documents[openIndex].text
                } else {
                    new = (try? files.read(url)).flatMap { String(data: $0, encoding: .utf8) }
                }
                // The index, which equals HEAD for a file with nothing staged —
                // "Staged" would claim a staged change that is not there.
                oldTitle = item.isUntracked ? "Not tracked" : "Index · \(item.path)"
                newTitle = item.change == .deleted ? "Deleted" : "Working tree · \(item.path)"
            }
        } catch {
            notice = "git: \(error)"
            return
        }
        guard let old, let new else {
            notice = "\(item.name) is not text, so there is nothing to show line by line."
            return
        }
        let language = Language.of(url)
        // A file that still exists opens in its tab with the diff over it,
        // so Done lands in the file; a deleted one has no tab to open.
        var documentID: Int?
        if item.change != .deleted, files.exists(url, followingLinks: true) {
            open([url], mode: .preview)
            documentID = active.id
        }
        let model = DiffModel(
            old: old, new: new, oldTitle: oldTitle, newTitle: newTitle,
            highlighter: language.highlighter, documentID: documentID,
            // Staged is the index, not the buffer; a deleted file has none.
            isEditable: item.group != .staged && documentID != nil, url: url
        )
        // Per-change buttons need both sides to be what git calls them; an
        // untracked or deleted file is all one change, staged or not whole.
        if !item.isUntracked, item.change != .deleted, item.originalPath == nil {
            model.sides = item.group == .staged ? .staged(path: item.path) : .workingTree(path: item.path)
        }
        show(model)
    }

    // MARK: - One change at a time

    /// The change's old lines back into the file in front, as one undo step
    /// — "→" beside a change of a working-tree comparison.
    func revertHunk(_ hunk: DiffHunk) {
        guard let diff = visibleDiff, diff.isEditable, case .workingTree = diff.sides,
              diff.documentID == active.id else { return }
        let reverted = HunkApply.revert(hunk, old: diff.diff.old, new: TextLines(active.text))
        // Through the diff's own editor: while the document is in a diff,
        // that is the editor showing it, and the main one is not mounted.
        if replaceWholeText(with: reverted, through: diff.newController) { diff.update(new: active.text) }
    }

    /// Writes the index with this one change of the working file staged —
    /// or, in a staged comparison, this one change taken back out — and
    /// re-diffs the comparison against the index git now has.
    func stageHunk(_ hunk: DiffHunk) {
        guard let diff = visibleDiff, let project, let repository = project.repository else { return }
        let path: String, index: String
        switch diff.sides {
        case .workingTree(let p):
            path = p
            index = HunkApply.apply(hunk, old: diff.diff.old, new: diff.diff.new)
        case .staged(let p):
            path = p
            index = HunkApply.revert(hunk, old: diff.diff.old, new: diff.diff.new)
        case .other:
            return
        }
        let owner = SessionRef(session: self)
        let staged: Bool = { if case .staged = diff.sides { return true } else { return false } }()
        // The comparison is found again on the way back, not carried: one
        // closed or replaced meanwhile is left alone.
        let comparison = ObjectIdentifier(diff)
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result { try repository.stageContents(index, of: path) }
            MainQueue.async {
                let session = owner.session
                switch result {
                case .failure(let error):
                    session.notice = "git: \(error)"
                case .success:
                    // The index is the old side of a working-tree comparison
                    // and the new side of a staged one.
                    if let diff = session.diff, ObjectIdentifier(diff) == comparison {
                        if staged { diff.update(new: index) } else { diff.update(old: index) }
                    }
                    session.project?.refreshStatus()
                }
            }
        }
    }

    func closeDiff() {
        diff = nil
    }

    /// Brings the next or previous change to the middle of the new side;
    /// the old side follows through the shared scroll.
    func stepDiff(forward: Bool) {
        guard let diff = visibleDiff, let hunk = diff.step(forward: forward) else { return }
        // The caret at the change's first character, nothing selected. A
        // deletion has no line of its own on the new side, so it is the line
        // that now follows it — or the end, after the last.
        let lines = diff.diff.new
        let starts = DiffAlignment.lineStarts(lines)
        let offset = hunk.new.lowerBound < starts.count
            ? starts[hunk.new.lowerBound]
            : (starts.last ?? 0) + (lines.lines.last?.count ?? 0)
        let controller = diff.newController
        // Not mounted yet when the comparison has only just opened. Then the
        // pair opens on the change in its first frame (the link, which the
        // first side drawn takes), and the caret follows a frame later —
        // by then the change is on screen, so that reveal does not scroll.
        if !controller.reveal(range: offset..<offset) {
            diff.scrollLink.reveal(slot: diff.topSlot(of: hunk))
            FrameTasks.after { controller.reveal(range: offset..<offset) }
        }
    }

    /// After an edit to the document a comparison is showing: re-diff.
    ///
    /// In the same frame as the edit whenever the last diff was quick, which
    /// is nearly always. The blank rows are stated in lines, so between an
    /// edit and its re-diff every gap below the edit sits a line out of place
    /// on the edited side, and the text around it jumped by a line and back.
    /// A file big enough that a diff costs a noticeable part of a frame waits
    /// for typing to pause instead, and takes the jump.
    func scheduleDiffRefresh() {
        guard let diff, diff.isEditable, diff.documentID == active.id,
              diff.newText != active.text else { return }
        diffGeneration &+= 1
        if diff.lastUpdateSeconds < 0.004 {
            diff.update(new: active.text)
            return
        }
        let generation = diffGeneration
        let owner = LanguageSessionRef(self)
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.12) {
            MainQueue.async {
                guard let session = owner.session, session.diffGeneration == generation,
                      let diff = session.diff, diff.documentID == session.active.id else { return }
                diff.update(new: session.active.text)
            }
        }
    }

    /// A comparison of two commits' copies — the COMMITS list's — which no
    /// tab stands behind.
    func showCommitDiff(_ model: DiffModel) { show(model) }

    private func show(_ model: DiffModel) {
        notice = nil
        diff = model
        if vimEnabled {
            FrameTasks.after { [weak self] in
                guard self?.visibleDiff === model else { return }
                model.newController.focus()
            }
        }
        // Straight to the first change: that is what a comparison is opened
        // to look at, and a file with one edit in its last screen would
        // otherwise open on a page of context.
        if !model.diff.isEmpty { stepDiff(forward: true) }
    }
}
