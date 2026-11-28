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

/// The right-click menu on COMMITS: a commit's hash and message, or one of
/// its files — the change it made, the file as it is now, where it is.
struct CommitMenu: View {
    struct Anchor {
        let commit: GitBlameCommit
        /// A file row of the commit; nil for the commit's own row.
        let file: GitCommitFile?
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
        let commit = anchor.commit
        let model = project.sourceControl
        let entries: [MenuEntry]
        if let file = anchor.file {
            // The file as it is in the working tree now, which a later commit
            // may have moved or deleted.
            let current = root.map { $0.appendingPathComponent(file.path) }
            let exists = current.map { FileManager.default.fileExists(atPath: $0.path) } ?? false
            entries = [
                Self.item(.openChanges, "Open Changes", enabled: model.commitChanges[commit.oid] != nil),
                Self.item(.openFile, "Open File", enabled: exists),
                Self.item(.openAtCommit, "Open File at This Commit", enabled: file.change != .deleted),
                .separator,
                Self.item(.containingFolder, "Open Containing Folder", enabled: exists),
                Self.item(.reveal, "Reveal in Explorer View", enabled: exists),
                .separator,
                Self.item(.copyPath, "Copy Path"),
                Self.item(.copyRelative, "Copy Relative Path"),
            ]
        } else {
            entries = [
                Self.item(.toggle, model.expandedCommits.contains(commit.oid) ? "Hide Files" : "Show Files"),
                .separator,
                Self.item(.copyHash, "Copy Commit Hash"),
                Self.item(.copyMessage, "Copy Commit Message"),
            ]
        }
        let panel = MenuDropdownPanel(
            entries: entries,
            onActivate: { [session, anchor] id in
                dismiss()
                guard let action = Action(rawValue: id.raw), let root else { return }
                let url = anchor.file.map { root.appendingPathComponent($0.path) }
                switch action {
                case .toggle: session.toggleCommit(commit.oid)
                case .copyHash: ClipboardBridge.write(commit.oid)
                case .copyMessage:
                    ClipboardBridge.write(commit.message.trimmingCharacters(in: .whitespacesAndNewlines))
                case .openChanges:
                    if let file = anchor.file, let changes = model.commitChanges[commit.oid] {
                        session.compareCommitFile(commit.oid, changes: changes, file: file)
                    }
                case .openFile:
                    if let url {
                        if session.visibleDiff != nil { session.closeDiff() }
                        session.open([url])
                    }
                case .openAtCommit:
                    if let file = anchor.file {
                        session.openRevision(file.path, at: .commit(commit.oid),
                                             label: commit.shortOID, key: commit.oid)
                    }
                case .containingFolder:
                    if let url, !TabContextMenu.launchExplorer(at: url.deletingLastPathComponent()) {
                        session.notice = "Could not launch LavaExplorer"
                    }
                case .reveal:
                    if let url { session.revealInExplorer(url) }
                case .copyPath:
                    if let url { ClipboardBridge.write(url.path) }
                case .copyRelative:
                    if let file = anchor.file { ClipboardBridge.write(file.path) }
                }
            },
            style: style
        )
        return panel
    }
}
