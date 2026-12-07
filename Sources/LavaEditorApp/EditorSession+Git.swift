import Foundation
import LavaDiffCore
import LavaGitCore
import LavaUI

struct GitHead: Equatable, Sendable {
    let repository: any WorkspaceRepository
    let oid: String

    static func read(containing url: URL, git: any WorkspaceGit) -> GitHead? {
        guard let repository = git.repository(containing: url), let oid = try? repository.headOID() else { return nil }
        return GitHead(repository: repository, oid: oid)
    }

    /// The same commit of the same working tree.
    static func == (a: GitHead, b: GitHead) -> Bool {
        a.oid == b.oid && a.repository.root == b.repository.root
    }
}

/// The last commit's copy of a document, split into lines once, which every
/// keystroke after that is diffed against.
struct GitBaseline: Sendable {
    let head: GitHead
    /// HEAD's lines, hashed once on the worker that fetched them: the gutter
    /// diffs every keystroke against them, and hashing the whole commit's
    /// copy each time was most of that diff.
    let lines: DiffBaseline
    /// Bumped on every fetch, so the marks memo knows a commit made in a
    /// terminal since is a different baseline even if the text is not.
    let generation: Int
}

/// Bars and fills down the editor for what changed since the last commit —
/// the gutter every editor with git in it has.
///
/// The commit's copy is fetched once per document, on a worker, and kept;
/// every edit after that is an in-memory diff against it. Asking git per
/// keystroke would be two process spawns per character typed.
extension EditorSession {
    /// Fetches HEAD's copy of the document at `index` and keeps it. Quietly
    /// keeps nothing for a file outside a repository, untracked or not text:
    /// none of those has a gutter to show.
    func refreshBaseline(_ index: Int) {
        guard documents.indices.contains(index), !documents[index].isRasterImage,
              let url = documents[index].url else { return }
        let id = documents[index].id
        baselineGeneration &+= 1
        let generation = baselineGeneration
        baselineRequests[id] = generation
        let owner = SessionRef(session: self)
        let git = git
        DispatchQueue.global(qos: .userInitiated).async {
            let head = GitHead.read(containing: url, git: git)
            var baseline: GitBaseline?
            if let head, case .text(let text)? = try? head.repository.contents(of: url, at: .commit(head.oid)) {
                baseline = GitBaseline(head: head, lines: DiffBaseline(TextLines(text).lines),
                                       generation: generation)
            }
            let fetched = baseline
            MainQueue.async {
                let session = owner.session
                guard session.baselineRequests[id] == generation else { return }
                session.baselineRequests[id] = nil
                if session.baselineHeads[id] != head {
                    session.blame.invalidate(path: url)
                    if session.active.id == id { session.dismissBlameCard() }
                }
                session.baselineHeads[id] = head
                if fetched != nil || session.gitBaselines[id] != nil {
                    session.gitBaselines[id] = fetched
                }
            }
        }
    }

    func baselineHunks(for id: Int, text: String, baseline: GitBaseline) -> [DiffHunk] {
        let key = GitDiffKey(text: text, baseline: baseline.generation)
        if let cached = baselineDiffCache[id], cached.key == key { return cached.hunks }
        let hunks = LineDiff.hunks(from: baseline.lines, to: TextLines(text).lines)
        baselineDiffCache[id] = (key, hunks)
        return hunks
    }

    /// Marks for a document — the one in front unless another pane shows
    /// another: what it has gained, changed and lost since the last commit.
    /// Empty without a baseline.
    ///
    /// Memoised on the document, its revision and length, the baseline and
    /// the look — the body is rebuilt for reasons that have nothing to do
    /// with the text, and a diff of a large file is not free. Not observed,
    /// for the same reason as `activeLineCount`'s memo: a write from inside
    /// the body that reads it would invalidate that body.
    func changeMarks(_ appearance: EditorAppearance, for shown: EditorDocument? = nil) -> [EditorLineMark] {
        let document = shown ?? active
        guard let base = gitBaselines[document.id], document.isLoaded else { return [] }
        let bytes = document.text.utf8.count
        // A few megabytes of buffer is a diff per keystroke the typing would
        // feel; nobody reads a gutter on a file that size anyway.
        guard bytes <= 4 << 20 else { return [] }
        let colors = ChangeColors(appearance)
        let fills = highlightsChangedLines
        let key = MarksKey(text: document.text, baseline: base.generation, fills: fills, colors: colors)
        if let cached = marksCache[document.id], cached.key == key { return cached.marks }

        let hunks = baselineHunks(for: document.id, text: document.text, baseline: base)
        // The gutter and scrollbar both read the bar, even with line fills disabled.
        let marks = hunks.map { hunk -> EditorLineMark in
            if hunk.isDeletion {
                return EditorLineMark(lines: hunk.new, bar: colors.removed)
            }
            let added = hunk.isInsertion
            return EditorLineMark(
                lines: hunk.new,
                bar: added ? colors.added : colors.modified,
                fill: fills ? (added ? colors.addedFill : colors.modifiedFill) : nil
            )
        }
        marksCache[document.id] = (key, marks)
        return marks
    }
}

/// The text itself rather than the window's edit count: an edit in one pane
/// must not re-diff the file another pane shows. Comparing a string with
/// an unchanged copy of itself is a pointer check; a changed one usually
/// differs in length.
struct GitDiffKey: Equatable {
    var text: String
    var baseline: Int
}

struct MarksKey: Equatable {
    var text: String
    var baseline: Int
    var fills: Bool
    var colors: ChangeColors
}

/// The session, carried to a worker and back. Only ever dereferenced inside
/// `MainQueue.async`, which runs on the frame loop's thread.
struct SessionRef: @unchecked Sendable {
    let session: EditorSession
}

/// Gutter colours: green for lines added, blue for lines changed, red for a
/// notch where lines were removed — the convention every editor shares, so
/// nobody has to learn it.
struct ChangeColors: Equatable {
    let added: Color
    let modified: Color
    let removed: Color
    let addedFill: Color
    let modifiedFill: Color

    init(_ appearance: EditorAppearance) {
        let surface = appearance.theme.inset
        if surface.luminance > 0.5 {
            added = Color(rgb24: 0x5c_a0_3a)
            modified = Color(rgb24: 0x4a_7f_b5)
            removed = Color(rgb24: 0xc4_3d_2f)
            addedFill = surface.mixed(with: added, 0.13)
            modifiedFill = surface.mixed(with: modified, 0.13)
        } else {
            added = Color(rgb24: 0x5f_b0_4a)
            modified = Color(rgb24: 0x4f_8f_d6)
            removed = Color(rgb24: 0xd9_53_4f)
            addedFill = Color(rgb24: 0x1b_2b_20)
            modifiedFill = Color(rgb24: 0x1b_25_33)
        }
    }
}
