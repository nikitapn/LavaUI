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
    /// The desktop entry's id, which is what the dock looks the list up by.
    static let appId = "LavaEditor"

    static func load() -> [RecentProjectKind: [String]] {
        var stored = JumpList.read(appId: appId)
        // First run since the lists lived in settings.json: carry them over
        // once, and forget the old keys so nothing reads them again.
        let missing = RecentProjectKind.allCases.filter { stored?[section: $0.sectionID] == nil }
        if !missing.isEmpty {
            stored = JumpList.update(appId: appId) { list in
                for kind in missing where list[section: kind.sectionID] == nil {
                    let old = AppSettings.value(forKey: kind.settingsKey, as: [String].self) ?? []
                    list.set(section(kind, RecentProjectPaths.normalized(old)))
                }
                order(&list)
            }
            for kind in missing { AppSettings.remove(kind.settingsKey) }
        }
        var out: [RecentProjectKind: [String]] = [:]
        for kind in RecentProjectKind.allCases {
            let paths = stored?[section: kind.sectionID]?.items.compactMap { $0.path ?? $0.arguments.first } ?? []
            out[kind] = RecentProjectPaths.normalized(paths)
        }
        return out
    }

    /// Changes one list under the file's lock, from what is in the file now
    /// — another window may have recorded something since this one read it.
    static func update(_ kind: RecentProjectKind, _ change: ([String]) -> [String]) -> [String] {
        var updated: [String] = []
        JumpList.update(appId: appId) { list in
            let current = list[section: kind.sectionID]?.items.compactMap { $0.path ?? $0.arguments.first } ?? []
            updated = RecentProjectPaths.normalized(change(RecentProjectPaths.normalized(current)))
            list.set(section(kind, updated))
            order(&list)
        }
        return updated
    }

    private static func section(_ kind: RecentProjectKind, _ paths: [String]) -> JumpList.Section {
        JumpList.Section(id: kind.sectionID, title: kind.sectionTitle, items: paths.map { path in
            // A workspace by its name, as the title bar calls it.
            kind == .workspace
                ? .opening(path, title: URL(fileURLWithPath: path).deletingPathExtension().lastPathComponent)
                : .opening(path)
        })
    }

    /// Workspaces above folders, as File → Open Recent has them.
    private static func order(_ list: inout JumpList) {
        let rank = [RecentProjectKind.workspace.sectionID: 0, RecentProjectKind.folder.sectionID: 1]
        list.sections = list.sections.enumerated().sorted { a, b in
            (rank[a.element.id] ?? 2, a.offset) < (rank[b.element.id] ?? 2, b.offset)
        }.map(\.element)
    }
}

struct WorkspaceOpening {
    let url: URL
    let snapshot: EditorSessionSnapshot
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
        recentProjectPaths[kind] = RecentProjects.update(kind) { RecentProjectPaths.recording(url, in: $0) }
    }

    private static var workspaceFilters: [FileDialog.Filter] {
        [.init(name: "Lava Workspaces", extensions: [EditorWorkspace.pathExtension])]
    }

    func saveWorkspaceAs() {
        let name = workspaceName ?? project?.name ?? "Workspace"
        guard let chosen = FileDialog.saveFile(
            title: "Save Workspace As", filters: Self.workspaceFilters,
            defaultName: "\(name).\(EditorWorkspace.pathExtension)"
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
        SessionPersistence.shared.adoptWorkspace(snapshot, at: url)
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
            let opening = WorkspaceOpening(url: url, snapshot: snapshot)
            if hasUnsavedWork {
                pendingWorkspace = opening
            } else {
                replaceWithWorkspace(opening)
            }
        } catch {
            notice = "Could not open \(url.lastPathComponent): \(error.localizedDescription)"
        }
    }

    func resolveWorkspaceOpening(save shouldSave: Bool) {
        guard let opening = pendingWorkspace else { return }
        pendingWorkspace = nil
        if shouldSave {
            for index in documents.indices where documents[index].isModified {
                guard saveDocument(index) else { return }
            }
        }
        replaceWithWorkspace(opening)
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
        closeDiff()
        gitBaselines.removeAll()
        tabDrag = nil
        tabScroll.scrollToTop()
    }

    private func replaceWithWorkspace(_ opening: WorkspaceOpening) {
        resetForNewSession()

        workspaceURL = opening.url
        applySession(opening.snapshot, revealActive: false)
        SessionPersistence.shared.adoptWorkspace(sessionSnapshot(useLivePosition: false), at: opening.url)
        if let root = project?.tree.root { rememberProjectPath(root, kind: .folder) }
        rememberProjectPath(opening.url, kind: .workspace)
    }

    private func flushOutgoingSession() {
        // On a command-line workspace launch there is no outgoing frame.
        // Preserve the implicit session exactly as it was on disk.
        if hasCheckpointed { checkpointSession() }
        SessionPersistence.shared.flush()
    }
}
