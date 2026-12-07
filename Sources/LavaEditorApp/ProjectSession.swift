import Foundation
import LavaExplorerCore
import LavaGitCore
import LavaProjectCore
import LavaUI
import Observation

/// The folder the editor has open: its tree, what git says about each row,
/// and a watcher that keeps both true without anyone pressing refresh.
///
/// Listing a folder happens on the frame loop — it is one `readdir`, and the
/// row should open in the same frame as the click. Git happens on a worker:
/// `status` over a large checkout is tens of milliseconds, and it re-runs
/// whenever anything changes.
@Observable
final class ProjectSession {
    private(set) var tree: ProjectTree
    /// `tree.rows`, kept rather than recomputed per body: the walk is the
    /// whole visible tree, and the body is rebuilt on every keystroke.
    private(set) var rows: [ProjectRow] = []
    private(set) var decorations = GitDecorations()
    /// The Explorer's sections: the files, then any an extension adds.
    let sections = SidebarSections()
    /// What `fileDecorations` extensions say about the rows, merged. See
    /// `ExtensionDecorations`.
    var extensionMarks = ProjectDecorations()
    /// Called whenever git is to be asked again — the folder watch saw a
    /// change — so the extensions' marks are asked again too.
    @ObservationIgnored var onRefresh: (() -> Void)?
    private(set) var branch: String?
    /// What git reports as changed — staged, unstaged, untracked, in
    /// conflict; never ignored. Paths are the repository's, not the tree's.
    private(set) var changes: [GitStatusEntry] = []
    /// The commits from HEAD, for the Source Control panel's COMMITS list.
    private(set) var log: GitLog?
    /// The row the keyboard and the highlight are on.
    var selected: String?
    /// The row whose name is being edited in place (F2), and the name so far.
    var renaming: String?
    var renameText = ""
    /// A row made by New File or New Folder that is still being named:
    /// Escape takes it away again while it is empty.
    @ObservationIgnored var creating: String?
    /// Whether the tree holds the keyboard — set to hand it back after a
    /// rename, which took it for the name field.
    var treeFocused = false
    /// The sidebar's row of views has the keyboard: Down or Enter there
    /// goes into the view, Ctrl+Up in the tree comes back to it.
    var activityFocused = false
    @ObservationIgnored var typeAhead = ProjectTypeAhead()

    @ObservationIgnored private(set) var repository: (any WorkspaceRepository)?
    /// `repository != nil`, observed: the repository is found on a worker
    /// after the tree is up, and a view that asked before then has to hear.
    private(set) var isInRepository = false
    /// Where the project sits relative to its repository; see `GitDecorations`.
    @ObservationIgnored private var repositoryPath: String? = ""
    @ObservationIgnored private var projectPath = ""
    @ObservationIgnored private var watcher: (any WorkspaceWatcher)?
    @ObservationIgnored private var statusRunning = false
    @ObservationIgnored private var statusAgain = false
    /// Told when the repository changed under the editor — a commit, a
    /// checkout — so the gutter's copy of HEAD can be fetched again.
    @ObservationIgnored var onRepositoryChanged: (() -> Void)?
    /// Told when watched project directories had writes, so open unmodified
    /// tabs can re-read external edits.
    @ObservationIgnored var onFoldersChanged: ((Set<String>) -> Void)?
    /// Told when git status changes, catching external edits in collapsed
    /// directories that are not directly watched.
    @ObservationIgnored var onStatusChanged: (() -> Void)?
    @ObservationIgnored let scroll = ScrollPosition()
    /// The tree's visible height, from layout: what a page is, and what
    /// "in sight" means for a row the keyboard moved to.
    @ObservationIgnored var viewportHeight: Float = 0
    /// The tree's top edge in the window, from layout, for finding the row
    /// under a right click.
    @ObservationIgnored var viewportTop: Float = 0
    /// The Source Control panel's own state. See `SourceControlModel`.
    let sourceControl = SourceControlModel()

    var name: String { tree.root.lastPathComponent }

    init(root: URL, expanded: Set<String> = [], files: any WorkspaceFiles = LocalWorkspaceFiles(),
         git: any WorkspaceGit = LocalWorkspaceGit()) {
        tree = ProjectTree(root: root, files: files)
        tree.restore(expanded: expanded)
        rows = tree.rows
        let owner = ProjectRef(project: self)
        watcher = files.watcher(quiet: 0.15, patience: 1.0) { changed in
            MainQueue.async { owner.project.foldersChanged(changed) }
        }
        DispatchQueue.global(qos: .userInitiated).async {
            let repository = git.repository(containing: root)
            MainQueue.async {
                owner.project.adopt(repository)
            }
        }
        rewatch()
    }

    deinit { watcher?.stop() }

    func close() { watcher?.stop() }

    // MARK: - The tree

    func toggle(_ path: String) {
        tree.toggle(path)
        changed()
    }

    /// Carries out what a key worked out (`ProjectTree.step`), keeping a
    /// newly selected row in sight.
    func apply(_ step: ProjectTreeStep, rowHeight: Float) {
        switch step {
        case .none:
            return
        case .select(let path):
            selected = path
            keepInSight(path, rowHeight: rowHeight)
        case .expand(let path):
            tree.setExpanded(path, true)
            changed()
        case .collapse(let path):
            tree.setExpanded(path, false)
            changed()
        }
    }

    private func keepInSight(_ path: String, rowHeight: Float) {
        guard let index = rows.firstIndex(where: { $0.node.path == path }) else { return }
        scroll.keepRowInSight(index, rowHeight: rowHeight, viewportHeight: viewportHeight)
    }

    /// `old` is now `new` on disk: the tree follows, keeping what was open,
    /// and the selection goes with it.
    func moved(_ old: String, to new: String) {
        tree.moved(old, to: new)
        if let selected, selected == old || selected.hasPrefix(old + "/") {
            self.selected = new + selected.dropFirst(old.count)
        }
        changed()
    }

    /// `path` was just made on disk: the folders above it open, and it is
    /// selected and in sight.
    func created(_ path: String, rowHeight: Float) {
        tree.reveal(path)
        tree.reload(ProjectTree.parent(of: path))
        changed()
        apply(.select(path), rowHeight: rowHeight)
    }

    /// The row at a window `y`, or nil below the last row.
    func row(atWindowY y: Float, rowHeight: Float) -> ProjectRow? {
        guard rowHeight > 0, y >= viewportTop else { return nil }
        let index = Int((y - viewportTop + scroll.offset) / rowHeight)
        return rows.indices.contains(index) ? rows[index] : nil
    }

    /// `path` has gone from disk. The selection moves to the row that took
    /// its place — the next one, or the one before at the end of a folder.
    func removed(_ path: String) {
        let before = rows
        let index = before.firstIndex { $0.node.path == path }
        tree.reload(ProjectTree.parent(of: path))
        changed()
        guard let index else { return }
        let gone = path + "/"
        let after = before[(index + 1)...].first { $0.node.path != path && !$0.node.path.hasPrefix(gone) }
        let replacement = after?.depth == before[index].depth ? after : nil
        selected = (replacement ?? before[..<index].last)?.node.path
    }

    /// Opens the folders above a file and selects it — what following the
    /// document in front looks like.
    func reveal(_ url: URL) {
        guard let path = tree.path(of: url), !path.isEmpty else { return }
        if selected == path, rows.contains(where: { $0.node.path == path }) { return }
        tree.reveal(path)
        selected = path
        changed()
    }

    private func changed() {
        rows = tree.rows
        rewatch()
    }

    private func rewatch() {
        var paths = Set(tree.visibleFolders.map { tree.url(of: $0).path })
        if let gitDirectory { paths.insert(gitDirectory) }
        watcher?.watch(paths)
    }

    /// `.git`, when it is a folder: watching it is how a commit made in a
    /// terminal reaches the editor. A worktree's `.git` is a file pointing
    /// elsewhere, and goes unwatched — status still refreshes on any change
    /// to the files themselves.
    private var gitDirectory: String? {
        guard let repository else { return nil }
        let dir = repository.root.appendingPathComponent(".git").path
        return tree.files.isDirectory(URL(fileURLWithPath: dir)) ? dir : nil
    }

    private func foldersChanged(_ changed: Set<String>) {
        var any = false
        var gitChanged = false
        var projectFolders = Set<String>()
        let gitPrefix = gitDirectory
        for folder in changed {
            if let gitPrefix, folder == gitPrefix || folder.hasPrefix(gitPrefix + "/") {
                gitChanged = true
                continue
            }
            projectFolders.insert(folder)
            guard let path = tree.path(of: URL(fileURLWithPath: folder)) else { continue }
            if tree.reload(path) { any = true }
        }
        if any { self.changed() }
        if !projectFolders.isEmpty { onFoldersChanged?(projectFolders) }
        // A file saved changes its status whether or not the listing moved.
        refreshStatus()
        if gitChanged { onRepositoryChanged?() }
    }

    /// Re-reads everything visible. For a menu command — the watcher does
    /// this on its own for anything it can see.
    func refresh() {
        for folder in tree.visibleFolders { tree.reload(folder) }
        changed()
        refreshStatus()
    }

    // MARK: - Git

    private func adopt(_ repository: (any WorkspaceRepository)?) {
        self.repository = repository
        isInRepository = repository != nil
        guard let repository else { return }
        let top = repository.root.resolvingSymlinksInPath().path
        let mine = tree.root.resolvingSymlinksInPath().path
        if mine == top {
            repositoryPath = ""
        } else if mine.hasPrefix(top + "/") {
            repositoryPath = nil
            projectPath = String(mine.dropFirst(top.count + 1))
        } else if top.hasPrefix(mine + "/") {
            repositoryPath = String(top.dropFirst(mine.count + 1))
        }
        rewatch()
        refreshStatus()
    }

    /// Asks git again, on a worker. Calls that arrive while one is running
    /// collapse into a single run after it: a build writing a hundred files
    /// is one more status, not a hundred queued.
    func refreshStatus() {
        // Before the repository check: a folder outside git has marks of
        // its own to ask for when its files change.
        onRefresh?()
        guard let repository else { return }
        if statusRunning {
            statusAgain = true
            return
        }
        statusRunning = true
        let owner = ProjectRef(project: self)
        let repositoryPath = self.repositoryPath
        let projectPath = self.projectPath
        let previousLog = log
        DispatchQueue.global(qos: .utility).async {
            // The commit list, read again only when HEAD moved: a status
            // refresh runs on every save, and the log would be the same.
            let head = try? repository.headOID()
            let log = head == previousLog?.head && previousLog != nil
                ? previousLog : (try? repository.log(limit: 300))
            let entries = (try? repository.status(ignored: true)) ?? []
            let changes = entries.filter { $0.kind != .ignored }
            let branch = try? repository.branch()
            let decorations = GitDecorations(
                entries: entries, repositoryPath: repositoryPath, projectPath: projectPath
            )
            MainQueue.async {
                let project = owner.project
                project.statusRunning = false
                if project.decorations != decorations { project.decorations = decorations }
                if project.branch != branch { project.branch = branch }
                if project.changes != changes {
                    project.changes = changes
                    project.onStatusChanged?()
                }
                if project.log != log { project.log = log }
                if project.statusAgain {
                    project.statusAgain = false
                    project.refreshStatus()
                }
            }
        }
    }
}

/// Carried to a worker and back; only dereferenced inside `MainQueue.async`.
struct ProjectRef: @unchecked Sendable {
    let project: ProjectSession
}
