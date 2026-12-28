import Foundation
import LavaExplorerCore
import LavaHost
import LavaUI

/// LavaExplorer — one folder, as a list.
///
/// Browse and open, copy by dropping, and throw away into the desktop's
/// Trash — the freedesktop one, shared with every other file manager. No
/// rename yet. A double-click on a folder goes in; a double-click on a file
/// asks the desktop to open it.
enum Layout {
    static let initialWidth: Float = 1100
    static let initialHeight: Float = 680
    static let minWidth: Float = 640
    static let minHeight: Float = 360
}

@main
struct LavaExplorerApp {
    static func main() {
        AppSettings.configure(appName: "LavaExplorer")
        let chooser = ChooserRequest.parse(Array(CommandLine.arguments.dropFirst()))
        let paths = Array(CommandLine.arguments.dropFirst().filter { !$0.hasPrefix("-") })
        // The workspace this window will open on, and so its profile: the
        // one named like the workspace in `lava.conf` (`2 = Work`), else the
        // one last picked. Asked before anything else, because the hand-off
        // below is to the explorer showing *that* profile. Not for a picker,
        // which is somebody else's dialog and keeps the profile last picked.
        let workspaceName = chooser == nil ? LavaHost.workspace()?.name : nil
        let profile = ExplorerSession.launchProfile(workspaceName: workspaceName)
        // A folder for the explorer already open: it becomes a tab there, and
        // this process has nothing left to do. See `ExplorerInstance`.
        if chooser == nil, ExplorerInstance.handOff(paths, profile: profile.id) { exit(0) }

        // Use Nebula locally. In client mode, open reads the compositor's
        // theme synchronously so the first frame can use it.
        Theme.current = .nebula

        // A picker is a dialog: a little smaller, named for what it asks, and
        // opened as a dialog of the window that asked — so the compositor
        // centres it there and neither gives it the explorer's remembered
        // size nor lets it overwrite that size when it closes.
        guard let editor = LavaHost.open(
            title: chooser?.title ?? "LavaExplorer",
            width: chooser == nil ? Layout.initialWidth : 860,
            height: chooser == nil ? Layout.initialHeight : 560,
            dialogParent: chooser.map { $0.parent ?? 0 }
        ) else { exit(1) }

        LavaHost.setMinimumSize(
            editor: editor, width: Layout.minWidth, height: Layout.minHeight
        )
        // Figtree and Caprasimo, as `File Explorer.dc.html` sets them.
        explorerFonts = ExplorerFonts.load(into: editor)

        let session = ExplorerSession(
            paths: paths + (chooser == nil ? LavaHost.takeLaunchFiles() : []),
            chooser: chooser,
            workspaceName: workspaceName
        )
        // Not for a picker: it is a dialog of somebody else's, and gone the
        // moment it is answered.
        if chooser == nil {
            ExplorerInstance.listen(profile: session.profiles.selectedID) { handed in
                session.showHandedOver(handed)
                LavaHost.raise()
            }
            LavaHost.onOpenFiles { session.showHandedOver($0) }
        }
        // Closing the last tab of a picker is Cancel, not a window left open
        // with nothing in it.
        session.requestClose = chooser == nil
            ? { editor.requestClose() }
            : { session.cancelChoosing() }

        LavaHost.run(
            editor: editor,
            menu: { menu(session: session, editor: editor) },
            onRawKey: { event in keys(event, session: session) },
            makeRoot: { ExplorerView(session: session) }
        )
        // The window closed with no choice made. The caller looks at the
        // answer file, not at this, but a picker that was closed did cancel.
        if chooser != nil { exit(1) }
    }

    private static func menu(session: ExplorerSession, editor: Editor) -> MenuBar {
        MenuBar {
            Menu("Explorer", id: "app") {
                MenuItem("About LavaExplorer", id: "app.about") {
                    FileHandle.standardError.write(Data(
                        "LavaExplorer · a folder, as a list\n".utf8
                    ))
                }
                MenuSeparator()
                MenuItem(
                    "Quit", id: "app.quit",
                    shortcut: KeyShortcut(KeyCode.q, .primary)
                ) { editor.requestClose() }
            }
            Menu("File", id: "file") {
                // Enter is handled in `keys` only when the address bar is
                // not focused — a menu shortcut would steal it from the field.
                MenuItem("Open", id: "file.open") { session.activate() }
                MenuItem(
                    "New Tab", id: "file.new-tab",
                    shortcut: KeyShortcut(KeyCode.t, .primary)
                ) { session.newTab() }
                MenuItem(
                    "Close Tab", id: "file.close-tab",
                    shortcut: KeyShortcut(KeyCode.w, .primary)
                ) { session.closeTab(id: session.tabSet.currentID) }
                // Ctrl+Shift+N in `keys`, for the reason Delete is there.
                MenuItem("New Folder", id: "file.new-folder") { session.startNewFolder() }
                // Shift+F4 in `keys`, as Dolphin has it.
                MenuItem("Open Terminal Here", id: "file.terminal") {
                    session.openTerminal()
                }
                MenuItem("Connect to Server\u{2026}", id: "file.connect") {
                    session.startConnect()
                }
                MenuItem("Extract Here", id: "file.extract-here") {
                    session.extractHere(session.selectedEntries)
                }
                MenuItem("Compress\u{2026}", id: "file.compress") {
                    session.startCompress(session.selectedEntries)
                }
                MenuItem(
                    "Reload", id: "file.reload",
                    shortcut: KeyShortcut(KeyCode.r, .primary)
                ) { session.reload() }
            }
            Menu("Edit", id: "edit") {
                // Ctrl+Z and Ctrl+Shift+Z are handled in `keys`, which leaves
                // them to the address bar while it is being typed in.
                MenuItem("Undo", id: "edit.undo") { session.undo() }
                MenuItem("Redo", id: "edit.redo") { session.redo() }
                MenuSeparator()
                MenuItem("Select All", id: "edit.select-all") { session.selectAll() }
                // Ctrl+C, X and V are in `keys`: in the address bar they are
                // the field's own.
                MenuItem("Cut", id: "edit.cut") { session.copyToClipboard(cut: true) }
                MenuItem("Copy", id: "edit.copy") { session.copyToClipboard(cut: false) }
                MenuItem("Paste", id: "edit.paste", isEnabled: session.canPaste) {
                    session.paste()
                }
                MenuItem("Copy Path", id: "edit.copy-path") {
                    session.copySelectedPath()
                }
                // F2 in `keys`, for the reason Delete is there.
                MenuItem("Rename", id: "edit.rename") { session.startRename() }
                // The selection when there are several, else the whole folder.
                MenuItem("Bulk Rename\u{2026}", id: "edit.bulk-rename") {
                    session.startBulkRename()
                }
                MenuSeparator()
                // Delete itself is handled in `keys`: a menu shortcut would
                // take it from the address bar while a path is being edited.
                MenuItem("Move to Trash", id: "edit.trash") {
                    session.deleteSelected(permanently: false)
                }
                MenuItem("Delete Permanently", id: "edit.delete") {
                    session.deleteSelected(permanently: true)
                }
                MenuItem("Empty Trash", id: "edit.empty-trash") {
                    session.askToEmptyTrash()
                }
            }
            Menu("View", id: "view") {
                MenuItem("Show Hidden Files", id: "view.hidden") {
                    session.toggleHidden()
                }
                MenuSeparator()
                MenuItem("Sort by Name", id: "view.sort-name") {
                    session.setSort(.name)
                }
                MenuItem("Sort by Size", id: "view.sort-size") {
                    session.setSort(.size)
                }
                MenuItem("Sort by Date", id: "view.sort-modified") {
                    session.setSort(.modified)
                }
                // Ctrl+1 / Ctrl+2 in `keys`, which leaves them to a field
                // being typed in.
                MenuItem("As List", id: "view.list") { session.setViewMode(.list) }
                MenuItem("As Icons", id: "view.icons") { session.setViewMode(.icons) }
            }
            if session.chooser == nil {
                Menu("Profiles", id: "profiles") {
                    for profile in session.profiles.profiles {
                        MenuItem(profile.name, id: MenuID("profiles.\(profile.id)"),
                                 isEnabled: session.canSelectProfile,
                                 isChecked: profile.id == session.profiles.selectedID) {
                            session.selectProfile(profile.id)
                        }
                    }
                    MenuSeparator()
                    MenuItem("New Profile…", id: "profiles.new", isEnabled: session.canSelectProfile) {
                        session.profileDraft = ""
                    }
                }
            }
            Menu("Go", id: "go") {
                MenuItem("Back", id: "go.back") { session.goBack() }
                MenuItem("Forward", id: "go.forward") { session.goForward() }
                MenuItem("Up", id: "go.up") { session.goUp() }
                MenuSeparator()
                MenuItem("Home", id: "go.home") { session.goHome() }
                MenuItem("Computer", id: "go.computer") { session.go("/") }
                MenuItem("Trash", id: "go.trash") { session.go(TrashPath.uri) }
            }
        }
    }

    /// Navigation keys. The address bar keeps Enter, Backspace and the
    /// arrows while it is focused — `onRawKey` runs first, so anything we
    /// consume here never reaches the field.
    private static func keys(_ event: InputEvent, session: ExplorerSession) -> Bool {
        guard event.x > 0 else { return false }
        let mods = Int32(event.y)
        let control = (mods & KeyMods.control) != 0
        let alt = (mods & KeyMods.alt) != 0
        let shift = (mods & KeyMods.shift) != 0
        // A field being typed in, not the file list holding focus: the list
        // is focusable too, and these keys are its.
        let typing = FocusManager.isEditingText

        // A dialog is up, and it has the keyboard: nothing reaches the list
        // behind it, as no pointer does (`OverlayStyle.modal`). Escape is its
        // Cancel; Enter, with no field to submit it, its solid answer — a
        // field's own Enter submits through the field. Keys for a field are
        // the field's; everything else is swallowed.
        if PromptDialog.isWaiting(session) {
            if event.button == KeyCode.escape {
                PromptDialog.cancel(session)
                return true
            }
            if event.button == KeyCode.enter, !typing {
                PromptDialog.confirm(session)
                return true
            }
            return !typing
        }

        // Before the field gets it: Escape in the new folder's name is
        // "never mind", not "stop typing".
        if event.button == KeyCode.escape, session.profileDraft != nil {
            session.profileDraft = nil
            return true
        }
        if event.button == KeyCode.escape, session.newFolderDraft != nil {
            session.cancelNewFolder()
            return true
        }
        if event.button == KeyCode.escape, session.renameDraft != nil {
            session.cancelRename()
            return true
        }
        if event.button == KeyCode.escape, session.bulkRenameDraft != nil {
            session.cancelBulkRename()
            return true
        }
        // Enter alone is a new line in the names; with Ctrl it is Rename.
        if event.button == KeyCode.enter, control, session.bulkRenameDraft != nil {
            session.commitBulkRename()
            return true
        }
        if event.button == KeyCode.escape, session.pendingOverwrite != nil {
            session.resolveOverwrite(false)
            return true
        }
        if event.button == KeyCode.escape, session.compressDraft != nil {
            session.cancelCompress()
            return true
        }
        if event.button == KeyCode.escape, session.passwordRequest != nil {
            session.cancelPassword()
            return true
        }
        if event.button == KeyCode.escape, session.remoteLogin != nil {
            session.cancelLogin()
            return true
        }
        if event.button == KeyCode.escape, session.connectDraft != nil {
            session.cancelConnect()
            return true
        }
        if event.button == KeyCode.escape, session.pendingTransfer != nil {
            session.resolveTransfer(nil)
            return true
        }
        // A picker's Escape is Cancel, as in every dialog — the name field
        // being focused included.
        if event.button == KeyCode.escape, session.chooser != nil,
           session.pendingErase == nil, session.newFolderDraft == nil,
           session.selectedEntries.count <= 1
        {
            session.cancelChoosing()
            return true
        }
        // Escape in the address bar: the half-typed path is thrown away and
        // the keyboard goes back to the files.
        if event.button == KeyCode.escape, typing, session.editingPathPane != nil {
            session.pathDraft = session.listing.path
            session.editingPathPane = nil
            return true
        }
        if typing && !control && !alt { return false }

        switch event.button {
        case KeyCode.enter where !typing:
            session.activate()
        case KeyCode.backspace where !typing && !control:
            session.goUp()
        case KeyCode.up where !typing && !alt:
            session.moveVertically(by: -1, extending: shift)
        case KeyCode.down where !typing:
            session.moveVertically(by: 1, extending: shift)
        // Across, in the icon view only: in the list there is nothing beside
        // a row, and Alt+Left/Right are Back and Forward in both.
        case KeyCode.left where !typing && !alt && session.viewMode == .icons:
            session.moveSelection(by: -1, extending: shift)
        case KeyCode.right where !typing && !alt && session.viewMode == .icons:
            session.moveSelection(by: 1, extending: shift)
        // Ctrl+1 and Ctrl+2, as Nautilus and Dolphin have them.
        case KeyCode.key1 where control:
            session.setViewMode(.list)
        case KeyCode.key1 + 1 where control:
            session.setViewMode(.icons)
        case KeyCode.a where control && !typing:
            session.selectAll()
        case KeyCode.c where control && !shift && !typing:
            session.copyToClipboard(cut: false)
        case KeyCode.x where control && !typing:
            session.copyToClipboard(cut: true)
        case KeyCode.v where control && !typing:
            session.paste()
        case KeyCode.f2 where !typing:
            session.startRename()
        case KeyCode.f4 where shift && !typing:
            session.openTerminal()
        case KeyCode.n where control && shift:
            session.startNewFolder()
        case KeyCode.z where control && !typing:
            if shift { session.redo() } else { session.undo() }
        case KeyCode.y where control && !typing:
            session.redo()
        case KeyCode.left where alt:
            session.goBack()
        case KeyCode.right where alt:
            session.goForward()
        case KeyCode.up where alt:
            session.goUp()
        case KeyCode.h where control:
            session.toggleHidden()
        case KeyCode.r where control:
            session.reload()
        case KeyCode.t where control:
            session.newTab()
        case KeyCode.w where control:
            session.closeTab(id: session.tabSet.currentID)
        case KeyCode.tab where control:
            session.cycleTab(by: shift ? -1 : 1)
        case KeyCode.pageDown where control:
            session.cycleTab(by: 1)
        case KeyCode.pageUp where control:
            session.cycleTab(by: -1)
        case KeyCode.delete where !typing:
            session.deleteSelected(permanently: shift)
        case KeyCode.escape where session.pendingErase != nil:
            session.resolveErase(false)
        case KeyCode.escape where !typing && session.selectedEntries.count > 1:
            session.clearSelection()
        case KeyCode.l where control:
            // Into the active pane's address bar, with the draft reloaded
            // from the current path so a half-typed address is thrown away.
            session.pathDraft = session.listing.path
            session.editingPathPane = session.layout.activePaneID
            ViewInvalidation.markDirty()
        default:
            return false
        }
        return true
    }
}
