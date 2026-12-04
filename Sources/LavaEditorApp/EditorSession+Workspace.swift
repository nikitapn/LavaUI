import Foundation
import LavaProjectCore
import LavaShell
import LavaUI

enum RecentProjectKind: CaseIterable {
    case folder, workspace

    /// Where the list was kept before it moved into the jump list, read once
    /// to carry it over.
    var settingsKey: String {
        switch self {
        case .folder: "recentFolders"
        case .workspace: "recentWorkspaces"
        }
    }

    /// Its section of the jump list.
    var sectionID: String {
        switch self {
        case .folder: "folders"
        case .workspace: "workspaces"
        }
    }

    var sectionTitle: String {
        switch self {
        case .folder: "Recent Folders"
        case .workspace: "Recent Workspaces"
        }
    }
}

/// The editor's recent workspaces and folders are its jump list
/// (`JumpList`, LavaShell): one file the dock reads too, so its icon's menu
/// offers the same lists as File → Open Recent, and nothing keeps a second
/// copy that could disagree.
enum RecentProjects {
    static func list(_ kind: RecentProjectKind) -> JumpListRecents {
        // A workspace by its name, as the title bar calls it.
        JumpListRecents(appId: "LavaEditor", sectionID: kind.sectionID, title: kind.sectionTitle,
                        itemTitle: kind == .workspace ? JumpListRecents.baseName : nil)
    }

    /// Workspaces first, so a new file lists them above folders, as File →
    /// Open Recent has them. The first run since the lists lived in
    /// settings.json carries them over.
    static func load() -> [RecentProjectKind: [String]] {
        var out: [RecentProjectKind: [String]] = [:]
        for kind in [RecentProjectKind.workspace, .folder] {
            out[kind] = list(kind).load(
                legacy: { AppSettings.value(forKey: kind.settingsKey, as: [String].self) },
                forgetLegacy: { AppSettings.remove(kind.settingsKey) }
            )
        }
        return out
    }

    static func update(_ kind: RecentProjectKind, _ change: ([String]) -> [String]) -> [String] {
        list(kind).update(change)
    }
}

struct WorkspaceOpening {
    enum Kind {
        case workspace
        case folder(hadSavedSnapshot: Bool)
    }

    let kind: Kind
    let url: URL
    let snapshot: EditorSessionSnapshot

    var displayName: String {
        switch kind {
        case .workspace: url.deletingPathExtension().lastPathComponent
        case .folder: url.lastPathComponent
        }
    }
}

extension EditorSession {
    var workspaceName: String? { workspaceURL?.deletingPathExtension().lastPathComponent }

    func visibleRecentPaths(_ kind: RecentProjectKind) -> [String] {
        (recentProjectPaths[kind] ?? []).filter { path in
            var isDirectory: ObjCBool = false
            return FileManager.default.fileExists(atPath: path, isDirectory: &isDirectory)
                && isDirectory.boolValue == (kind == .folder)
        }
    }

    func clearRecentProjectPaths(_ kind: RecentProjectKind) {
        recentProjectPaths[kind] = RecentProjects.update(kind) { _ in [] }
    }

    func rememberProjectPath(_ url: URL, kind: RecentProjectKind) {
        guard !isRemote else { return }
        recentProjectPaths[kind] = RecentProjects.update(kind) { RecentProjectPaths.recording(url, in: $0) }
    }

    private static var workspaceFilters: [FileDialog.Filter] {
        [.init(name: "Lava Workspaces", extensions: [EditorWorkspace.pathExtension])]
    }

    func saveWorkspaceAs() {
        let name = workspaceName ?? project?.name ?? "Workspace"
        guard let chosen = FileDialog.saveFile(
            title: "Save Workspace As", filters: Self.workspaceFilters,
            defaultName: "\(name).\(EditorWorkspace.pathExtension)",
            directory: workspaceURL?.deletingLastPathComponent() ?? project?.tree.root
        ) else { return }
        let url = chosen.pathExtension.lowercased() == EditorWorkspace.pathExtension
            ? chosen.standardizedFileURL
            : chosen.appendingPathExtension(EditorWorkspace.pathExtension).standardizedFileURL

        // Check the final filename as the picker only confirms overwrites
        // against the name it returns, before we append the extension.
        if url.path != chosen.standardizedFileURL.path,
           FileManager.default.fileExists(atPath: url.path) {
            notice = "\(url.lastPathComponent) already exists. Choose its full filename to replace it."
            return
        }
        flushOutgoingSession()
        var snapshot = sessionSnapshot()
        snapshot.showsSidebar = showsSidebar
        snapshot.sidebarFraction = sidebarFraction
        do {
            try SessionPersistence.writeWorkspace(snapshot, to: url)
        } catch {
            notice = "Could not save \(url.lastPathComponent): \(error.localizedDescription)"
            return
        }
        workspaceURL = url
        SessionPersistence.shared.adopt(snapshot, at: .workspace(url))
        rememberProjectPath(url, kind: .workspace)
        notice = "Saved workspace \(url.deletingPathExtension().lastPathComponent)"
    }

    func openWorkspaceDialog() {
        guard pendingWorkspace == nil,
              let url = FileDialog.openFile(title: "Open Workspace", filters: Self.workspaceFilters)
        else { return }
        openWorkspace(url)
    }

    func openWorkspace(_ chosen: URL) {
        guard pendingWorkspace == nil else { return }
        let url = chosen.standardizedFileURL
        if workspaceURL == url {
            rememberProjectPath(url, kind: .workspace)
            return
        }
        do {
            let snapshot = try EditorWorkspace.decode(Data(contentsOf: url), at: url)
            let opening = WorkspaceOpening(kind: .workspace, url: url, snapshot: snapshot)
            if hasUnsavedWork {
                pendingWorkspace = opening
            } else {
                replaceSession(with: opening)
            }
        } catch {
            notice = "Could not open \(url.lastPathComponent): \(error.localizedDescription)"
        }
    }

    /// Switches to a local project folder, flushing the outgoing session and
    /// restoring the saved session for `root` (or a clean session on first open).
    func switchToFolder(_ root: URL) {
        guard pendingWorkspace == nil else { return }
        let saved = FolderSessionStore.load(for: root, in: SessionPersistence.folderSessionsDirectory)
        var snapshot = saved ?? EditorSessionSnapshot(
            projectRoot: root.path,
            expandedFolders: [],
            showsSidebar: true,
            sidebarFraction: sidebarFraction
        )
        snapshot.projectRoot = root.path
        let opening = WorkspaceOpening(kind: .folder(hadSavedSnapshot: saved != nil), url: root, snapshot: snapshot)
        if hasUnsavedWork {
            pendingWorkspace = opening
        } else {
            replaceSession(with: opening)
        }
    }

    func resolveWorkspaceOpening(save shouldSave: Bool) {
        guard let opening = pendingWorkspace else { return }
        pendingWorkspace = nil
        if shouldSave, !saveAllBuffers() { return }
        replaceSession(with: opening)
    }

    /// Leaves the workspace — saved as it stands — for the session the
    /// window had without one.
    ///
    /// Refused while anything is unsaved rather than asked about: the files
    /// belong to the workspace being left, and a question that offers to
    /// discard them is one keystroke from losing work for a menu item.
    func closeWorkspace() {
        guard workspaceURL != nil else { return }
        if hasUnsavedWork {
            notice = "Save or close the modified files before closing the workspace."
            return
        }
        resetForNewSession()
        workspaceURL = nil
        if let path = AppSettings.value(forKey: "lastFolder", as: String.self), !path.isEmpty,
           files.isDirectory(URL(fileURLWithPath: path, isDirectory: true)) {
            let root = URL(fileURLWithPath: path, isDirectory: true).standardizedFileURL
            let saved = FolderSessionStore.load(for: root, in: SessionPersistence.folderSessionsDirectory)
            var snapshot = saved ?? EditorSessionSnapshot(projectRoot: root.path, expandedFolders: [], showsSidebar: true)
            snapshot.projectRoot = root.path
            applySession(snapshot, revealActive: false)
            SessionPersistence.shared.adopt(sessionSnapshot(useLivePosition: false),
                                            at: .folder(root), markSaved: saved != nil)
            return
        }
        SessionPersistence.shared.adoptImplicit()
        restoreImplicitSession()
    }

    private func resetForNewSession() {
        flushOutgoingSession()
        notice = nil
        cancelPendingClose()
        find = FindState()
        findQueryFocused = false
        gotoOpen = false
        gotoFocused = false
        sidePreview = nil
        inlineChat = nil
        dismissHover()
        completion = nil
        updateWhichKey(pending: "")
        closeAllDiffTabs()
        if !vimMarks.isEmpty {
            for document in documents { archiveVimMarks(in: document) }
        }
        gitBaselines.removeAll()
        tabDrag = nil
        tabScroll.scrollToTop()
    }

    private func replaceSession(with opening: WorkspaceOpening) {
        resetForNewSession()

        switch opening.kind {
        case .workspace:
            workspaceURL = opening.url
            applySession(opening.snapshot, revealActive: false)
            SessionPersistence.shared.adopt(sessionSnapshot(useLivePosition: false), at: .workspace(opening.url))
            if let root = project?.tree.root { rememberProjectPath(root, kind: .folder) }
            rememberProjectPath(opening.url, kind: .workspace)
        case .folder(let hadSavedSnapshot):
            workspaceURL = nil
            applySession(opening.snapshot, revealActive: false)
            SessionPersistence.shared.adopt(sessionSnapshot(useLivePosition: false),
                                            at: .folder(opening.url), markSaved: hadSavedSnapshot)
            if !isRemote { AppSettings.set(opening.url.path, forKey: "lastFolder") }
            rememberProjectPath(opening.url, kind: .folder)
        }
    }

    func flushOutgoingSession() {
        // On a command-line workspace or folder launch there is no outgoing frame.
        // Preserve the previous session exactly as it was on disk.
        if hasCheckpointed { checkpointSession() }
        SessionPersistence.shared.flush()
    }
}
