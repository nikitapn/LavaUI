import Foundation
import LavaGitCore
import LavaProjectCore
import LavaUI

/// The right-click menu on the Source Control panel's changes: what can be
/// done to the rows it was opened on — every selected row when the click
/// landed on one of them, else that row; a group's header is all of its
/// files. The same in-window menu as a tab's (`TabContextMenu`).
///
/// VS Code's, without what this editor has nothing behind: no remote to open
/// a file on, no file history, no review. "Open File (HEAD)" waits for a
/// read-only tab that is not a diff.
struct SourceControlMenu: View {
    struct Anchor {
        let items: [SourceControlList.Item]
        let x: Float
        let y: Float
    }

    let session: EditorSession
    let project: ProjectSession
    let items: [SourceControlList.Item]
    let style: MenuBarStyle
    let dismiss: () -> Void

    private enum Action: String {
        case openChanges, openFile, openHead, stage, unstage, discard, stash
        case containingFolder, reveal, copyPatch, copyPath, copyRelative
    }

    private static func item(_ action: Action, _ title: String, enabled: Bool = true) -> MenuEntry {
        .item(MenuItemModel(id: MenuID(action.rawValue), title: title, isEnabled: enabled))
    }

    @ViewBuilder var body: some View {
        let panel = makePanel()
        if let font = session.fonts.tab { panel.font(font) } else { panel }
    }

    private func makePanel() -> MenuDropdownPanel {
        let root = project.repository?.root
        let one = items.count == 1 ? items.first : nil
        let openable = items.filter { $0.change != .deleted }
        let toStage = items.filter { $0.group != .staged }
        let toUnstage = items.filter { $0.group == .staged }
        let toDiscard = items.filter { $0.group == .changes }
        let paths = Self.unique(items.map(\.path))
        var entries: [MenuEntry] = [
            Self.item(.openChanges, "Open Changes", enabled: one != nil),
            Self.item(.openFile, openable.count > 1 ? "Open Files" : "Open File", enabled: !openable.isEmpty),
            // A file new since HEAD has no HEAD copy.
            Self.item(.openHead, "Open File (HEAD)", enabled: one.map { !$0.isUntracked && $0.change != .added } ?? false),
            .separator,
        ]
        if !toStage.isEmpty { entries.append(Self.item(.stage, "Stage Changes")) }
        if !toUnstage.isEmpty { entries.append(Self.item(.unstage, "Unstage Changes")) }
        if !toDiscard.isEmpty { entries.append(Self.item(.discard, "Discard Changes")) }
        entries += [
            Self.item(.stash, "Stash Changes"),
            .separator,
            Self.item(.containingFolder, "Open Containing Folder", enabled: one != nil),
            Self.item(.reveal, "Reveal in Explorer View", enabled: one.map { $0.change != .deleted } ?? false),
            .separator,
            Self.item(.copyPatch, "Copy Changes (Patch)"),
            Self.item(.copyPath, paths.count > 1 ? "Copy Paths" : "Copy Path"),
            Self.item(.copyRelative, paths.count > 1 ? "Copy Relative Paths" : "Copy Relative Path"),
        ]
        let panel = MenuDropdownPanel(
            entries: entries,
            onActivate: { [session, items] id in
                dismiss()
                guard let action = Action(rawValue: id.raw), let root else { return }
                switch action {
                case .openChanges:
                    if let one { session.compareChange(one) }
                case .openFile:
                    if session.visibleDiff != nil { session.closeDiff() }
                    session.open(Self.unique(openable.map(\.path)).map { root.appendingPathComponent($0) })
                case .openHead:
                    if let one {
                        session.openRevision(one.originalPath ?? one.path, at: .head, label: "HEAD", key: "HEAD")
                    }
                case .stage: session.stage(toStage)
                case .unstage: session.unstage(toUnstage)
                case .discard: session.requestDiscard(toDiscard)
                case .stash: session.stash(items)
                case .containingFolder:
                    if let one, !TabContextMenu.launchExplorer(
                        at: root.appendingPathComponent(one.path).deletingLastPathComponent()) {
                        session.notice = "Could not launch LavaExplorer"
                    }
                case .reveal:
                    if let one { session.revealInExplorer(root.appendingPathComponent(one.path)) }
                case .copyPatch: session.copyPatch(items)
                case .copyPath:
                    ClipboardBridge.write(paths.map { root.appendingPathComponent($0).path }.joined(separator: "\n"))
                case .copyRelative:
                    ClipboardBridge.write(paths.joined(separator: "\n"))
                }
            },
            style: style
        )
        return panel
    }

    /// A file staged and then edited again is a row in each group; it is one
    /// file to open or copy.
    static func unique(_ paths: [String]) -> [String] {
        var seen = Set<String>()
        return paths.filter { seen.insert($0).inserted }
    }

    /// Where an in-window menu goes: at the pointer, kept inside the window.
    static func placement(_ x: Float, _ y: Float) -> OverlayPlacement {
        OverlayPlacement { context in
            let width = context.idealSize.width
            let height = context.idealSize.height
            return OverlayFrame(x: min(max(0, x), max(0, context.viewport.width - width)),
                                y: min(max(0, y), max(0, context.viewport.height - height)),
                                width: width, height: height)
        }
    }
}

/// The right-click menu on COMMITS: commits' hashes and messages, or files
/// of them — the change, the file now, the file as the commit left it,
/// where it is. On every selected row of the kind clicked, when the click
/// landed among them.
struct CommitMenu: View {
    /// One row: a commit, or one of its files.
    struct Target {
        let commit: GitBlameCommit
        let file: GitCommitFile?
    }

    struct Anchor {
        let commit: GitBlameCommit
        /// A file row of the commit; nil for the commit's own row.
        let file: GitCommitFile?
        /// What the menu acts on, in list order: the row clicked, or every
        /// selected row of its kind.
        let targets: [Target]
        let x: Float
        let y: Float
    }

    let session: EditorSession
    let project: ProjectSession
    let anchor: Anchor
    let style: MenuBarStyle
    let dismiss: () -> Void

    private enum Action: String {
        case toggle, copyHash, copyMessage
        case openChanges, openFile, openAtCommit, containingFolder, reveal, copyPath, copyRelative
    }

    private static func item(_ action: Action, _ title: String, enabled: Bool = true) -> MenuEntry {
        .item(MenuItemModel(id: MenuID(action.rawValue), title: title, isEnabled: enabled))
    }

    @ViewBuilder var body: some View {
        let panel = makePanel()
        if let font = session.fonts.tab { panel.font(font) } else { panel }
    }

    private func makePanel() -> MenuDropdownPanel {
        let root = project.repository?.root
        let model = project.sourceControl
        let targets = anchor.targets.isEmpty ? [Target(commit: anchor.commit, file: anchor.file)] : anchor.targets
        let many = targets.count > 1
        let files = targets.compactMap { target in target.file.map { (commit: target.commit, file: $0) } }
        // The files as they are in the working tree now, which a later
        // commit may have moved or deleted.
        let paths = SourceControlMenu.unique(files.map(\.file.path))
        let existing = paths.filter { path in
            root.map { FileManager.default.fileExists(atPath: $0.appendingPathComponent(path).path) } ?? false
        }
        let atCommit = files.filter { $0.file.change != .deleted }
        let entries: [MenuEntry]
        if anchor.file != nil {
            entries = [
                Self.item(.openChanges, "Open Changes",
                          enabled: !many && model.commitChanges[anchor.commit.oid] != nil),
                Self.item(.openFile, many ? "Open Files" : "Open File", enabled: !existing.isEmpty),
                Self.item(.openAtCommit, many ? "Open Files at Their Commits" : "Open File at This Commit",
                          enabled: !atCommit.isEmpty),
                .separator,
                Self.item(.containingFolder, "Open Containing Folder", enabled: !many && !existing.isEmpty),
                Self.item(.reveal, "Reveal in Explorer View", enabled: !many && !existing.isEmpty),
                .separator,
                Self.item(.copyPath, many ? "Copy Paths" : "Copy Path"),
                Self.item(.copyRelative, many ? "Copy Relative Paths" : "Copy Relative Path"),
            ]
        } else {
            entries = [
                Self.item(.toggle, model.expandedCommits.contains(anchor.commit.oid) ? "Hide Files" : "Show Files",
                          enabled: !many),
                .separator,
                Self.item(.copyHash, many ? "Copy Commit Hashes" : "Copy Commit Hash"),
                Self.item(.copyMessage, many ? "Copy Commit Messages" : "Copy Commit Message"),
            ]
        }
        let commit = anchor.commit
        let panel = MenuDropdownPanel(
            entries: entries,
            onActivate: { [session, anchor] id in
                dismiss()
                guard let action = Action(rawValue: id.raw), let root else { return }
                switch action {
                case .toggle: session.toggleCommit(commit.oid)
                case .copyHash:
                    ClipboardBridge.write(targets.map(\.commit.oid).joined(separator: "\n"))
                case .copyMessage:
                    // Newest first, as listed, a blank line between them.
                    ClipboardBridge.write(targets.map {
                        $0.commit.message.trimmingCharacters(in: .whitespacesAndNewlines)
                    }.joined(separator: "\n\n"))
                case .openChanges:
                    if let file = anchor.file, let changes = model.commitChanges[commit.oid] {
                        session.compareCommitFile(commit.oid, changes: changes, file: file)
                    }
                case .openFile:
                    if session.visibleDiff != nil { session.closeDiff() }
                    session.open(existing.map { root.appendingPathComponent($0) })
                case .openAtCommit:
                    for target in atCommit {
                        session.openRevision(target.file.path, at: .commit(target.commit.oid),
                                             label: target.commit.shortOID, key: target.commit.oid)
                    }
                case .containingFolder:
                    if let path = existing.first, !TabContextMenu.launchExplorer(
                        at: root.appendingPathComponent(path).deletingLastPathComponent()) {
                        session.notice = "Could not launch LavaExplorer"
                    }
                case .reveal:
                    if let path = existing.first { session.revealInExplorer(root.appendingPathComponent(path)) }
                case .copyPath:
                    ClipboardBridge.write(paths.map { root.appendingPathComponent($0).path }.joined(separator: "\n"))
                case .copyRelative:
                    ClipboardBridge.write(paths.joined(separator: "\n"))
                }
            },
            style: style
        )
        return panel
    }
}
