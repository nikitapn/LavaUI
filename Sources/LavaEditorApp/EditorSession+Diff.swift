import Foundation
import LavaDiffCore
import LavaGitCore
import LavaProjectCore
import LavaUI

/// Comparisons: the document in front against what git has, or one file
/// against another.
extension EditorSession {
    /// The comparison shown when the active tab is a diff tab.
    var visibleDiff: DiffModel? {
        documents.indices.contains(activeIndex) ? documents[activeIndex].diff : nil
    }

    /// Finds an open normal file tab matching a diff's file (if any).
    func diffSourceIndex(for model: DiffModel) -> Int? {
        if let id = model.documentID,
           let idx = documents.firstIndex(where: { $0.id == id && $0.diff == nil && $0.preview == nil }) {
            return idx
        }
        guard let url = model.url?.standardizedFileURL else { return nil }
        return documents.firstIndex {
            $0.diff == nil && $0.preview == nil && $0.url?.standardizedFileURL == url
        }
    }

    /// Compares the buffer in front — unsaved edits included — with the file
    /// as it was in the last commit, opening a dedicated `(HEAD)` diff tab.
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
        refreshBaseline(activeIndex)
        let newTitle = document.isModified ? "Editor · \(path) (unsaved)" : "Working tree · \(path)"
        openDiffTab(
            DiffModel(
                old: headText, new: document.text, oldTitle: oldTitle, newTitle: newTitle,
                tabTitle: "\(document.name) (HEAD)",
                tabKey: "head:\(url.standardizedFileURL.path)",
                highlighter: document.language.highlighter, documentID: document.id, isEditable: true, url: url
            ),
            mode: .normal
        )
    }

    /// Opens a diff tab comparing `old` with `new`.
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
        let newText: String
        let sourceID: Int?
        if let openIndex = documents.firstIndex(where: {
            $0.diff == nil && $0.preview == nil && $0.url?.standardizedFileURL == new.standardizedFileURL && $0.isLoaded
        }) {
            reloadIfChangedOnDisk(openIndex)
            newText = documents[openIndex].text
            sourceID = documents[openIndex].id
        } else {
            do {
                guard let text = String(data: try files.read(new), encoding: .utf8) else {
                    notice = "\(new.lastPathComponent) is not valid UTF-8, so there is nothing to compare."
                    return
                }
                newText = text
                sourceID = nil
            } catch {
                notice = "Could not read \(new.path): \(error.localizedDescription)"
                return
            }
        }
        openDiffTab(
            DiffModel(
                old: oldText, new: newText, oldTitle: Self.title(old), newTitle: Self.title(new),
                tabTitle: "\(old.lastPathComponent) ↔ \(new.lastPathComponent)",
                tabKey: "files:\(old.standardizedFileURL.path):\(new.standardizedFileURL.path)",
                highlighter: Language.of(new).highlighter, documentID: sourceID, isEditable: true, url: new
            ),
            mode: .normal
        )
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
                    $0.diff == nil && $0.preview == nil && $0.url?.standardizedFileURL == url.standardizedFileURL && $0.isLoaded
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
        let sourceID = documents.first(where: {
            $0.diff == nil && $0.preview == nil && $0.url?.standardizedFileURL == url.standardizedFileURL
        })?.id
        let isStaged = item.group == .staged
        let tabTitle = isStaged ? "\(item.name) (Index)" : "\(item.name) (Working Tree)"
        let tabKey = (isStaged ? "staged:" : "working:") + url.standardizedFileURL.path
        let isEditable = !isStaged && item.change != .deleted && files.exists(url, followingLinks: true)
        let model = DiffModel(
            old: old, new: new, oldTitle: oldTitle, newTitle: newTitle,
            tabTitle: tabTitle, tabKey: tabKey,
            highlighter: language.highlighter, documentID: sourceID,
            isEditable: isEditable, url: url
        )
        // Per-change buttons need both sides to be what git calls them; an
        // untracked or deleted file is all one change, staged or not whole.
        if !item.isUntracked, item.change != .deleted, item.originalPath == nil {
            model.sides = isStaged ? .staged(path: item.path) : .workingTree(path: item.path)
        }
        openDiffTab(model, mode: .preview)
    }

    // MARK: - One change at a time

    /// The change's old lines back into the file in front, as one undo step
    /// — "→" beside a change of a working-tree comparison.
    func revertHunk(_ hunk: DiffHunk) {
        guard let diff = visibleDiff, diff.isEditable, case .workingTree = diff.sides else { return }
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
                    if let diff = session.documents.compactMap(\.diff).first(where: { ObjectIdentifier($0) == comparison }) {
                        if staged { diff.update(new: index) } else { diff.update(old: index) }
                    }
                    session.project?.refreshStatus()
                }
            }
        }
    }

    /// Closes the active tab when it is a diff tab.
    func closeDiff() {
        guard documents.indices.contains(activeIndex), documents[activeIndex].diff != nil else { return }
        close(activeIndex)
    }

    /// Closes all open diff tabs (for session reset or branch checkout).
    func closeAllDiffTabs() {
        let indices = documents.indices.filter { documents[$0].diff != nil }.reversed()
        for idx in indices { close(idx) }
    }

    /// Brings the next or previous change to the middle of the new side;
    /// the old side follows through the shared scroll.
    func stepDiff(forward: Bool) {
        guard let diff = visibleDiff, let hunk = diff.step(forward: forward) else { return }
        let lines = diff.diff.new
        let starts = DiffAlignment.lineStarts(lines)
        let offset = hunk.new.lowerBound < starts.count
            ? starts[hunk.new.lowerBound]
            : (starts.last ?? 0) + (lines.lines.last?.count ?? 0)
        let controller = diff.newController
        if !controller.reveal(range: offset..<offset) {
            diff.scrollLink.reveal(slot: diff.topSlot(of: hunk))
            FrameTasks.after { controller.reveal(range: offset..<offset) }
        }
    }

    /// After an edit to the document a comparison is showing: re-diff.
    func scheduleDiffRefresh() {
        guard documents.indices.contains(activeIndex) else { return }
        let current = documents[activeIndex]
        if let diff = current.diff, diff.isEditable, diff.newText != current.text {
            diffGeneration &+= 1
            if diff.lastUpdateSeconds < 0.004 {
                diff.update(new: current.text)
                return
            }
            let generation = diffGeneration
            let tabID = current.id
            let owner = LanguageSessionRef(self)
            DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.12) {
                MainQueue.async {
                    guard let session = owner.session, session.diffGeneration == generation,
                          let idx = session.documents.firstIndex(where: { $0.id == tabID }),
                          let diff = session.documents[idx].diff else { return }
                    diff.update(new: session.documents[idx].text)
                }
            }
        } else if current.diff == nil, current.preview == nil, let url = current.url?.standardizedFileURL {
            // Keep any open editable diff tabs for this file in sync with edits in the normal tab.
            for idx in documents.indices {
                guard let diff = documents[idx].diff, diff.isEditable,
                      diff.url?.standardizedFileURL == url else { continue }
                if documents[idx].text != current.text {
                    documents[idx].text = current.text
                    documents[idx].isModified = current.isModified
                    diff.update(new: current.text)
                }
            }
        }
    }

    /// A comparison of two commits' copies — the COMMITS list's — opened as a
    /// read-only preview diff tab.
    func showCommitDiff(_ model: DiffModel) { openDiffTab(model, mode: .preview) }

    /// Opens `model` in its own tab (reusing an existing tab with the same
    /// `tabKey` or replacing a clean preview tab when `mode == .preview`).
    func openDiffTab(_ model: DiffModel, mode: EditorTabPolicy.OpenMode = .preview) {
        notice = nil
        if let key = model.tabKey,
           let existing = documents.firstIndex(where: { $0.diff?.tabKey == key }) {
            documents[existing].diff = model
            documents[existing].text = model.newText
            if let sourceIdx = diffSourceIndex(for: model) {
                documents[existing].isModified = documents[sourceIdx].isModified
            } else if !model.isEditable {
                documents[existing].isModified = false
            }
            if mode != .preview { keepTabOpen(existing) }
            activate(existing)
        } else {
            var doc = EditorDocument(
                id: takeID(), url: nil, text: model.newText, diff: model,
                tabState: mode == .preview ? .preview : .open, isLoaded: true
            )
            if let sourceIdx = diffSourceIndex(for: model) {
                doc.isModified = documents[sourceIdx].isModified
            }
            if mode == .preview,
               let previewIdx = documents.firstIndex(where: { $0.tabState == .preview && !$0.isModified }) {
                forgetTab(documents[previewIdx].id)
                documents[previewIdx] = doc
                activate(previewIdx)
            } else {
                documents.append(doc)
                activate(documents.count - 1)
            }
        }
        if vimEnabled {
            FrameTasks.after { [weak self] in
                guard self?.visibleDiff === model else { return }
                model.newController.focus()
            }
        }
        if !model.diff.isEmpty { stepDiff(forward: true) }
    }
}
