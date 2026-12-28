import Foundation
import LavaHost
import LavaProjectCore
import LavaSystem
import LavaUI

/// A plain text editor: tabs, find and replace, syntax colouring, soft wrap.
///
/// The point of it is `EditorView` — everything about the buffer (undo,
/// selection, grapheme-correct motion, wrapping) is the framework's, and this
/// target is the shell around it: which files are open, where they came from,
/// and where they are written back.
public struct LavaEditorApp {
    /// The Ctrl keys Vim mode takes before the menu shortcuts: Normal and
    /// Visual mode's, or the command line's editing keys while a prompt is
    /// open. Insert mode takes none.
    static func vimTakes(_ key: Int32, status: String) -> Bool {
        // Insert mode keeps the editor's Ctrl keys, but for Vim's Ctrl+O
        // (one Normal-mode command) — not Open — and Ctrl+R (a register).
        if status == VimEditing.Mode.insert.rawValue { return key == KeyCode.o || key == KeyCode.r }
        if status.hasPrefix(":") || status.hasPrefix("/") || status.hasPrefix("?") {
            return [KeyCode.w, KeyCode.u, KeyCode.b, KeyCode.e, KeyCode.h, KeyCode.p, KeyCode.n].contains(key)
        }
        return [KeyCode.b, KeyCode.f, KeyCode.v, KeyCode.r, KeyCode.o, KeyCode.i, KeyCode.a, KeyCode.x,
                KeyCode.d, KeyCode.u, KeyCode.e, KeyCode.y, KeyCode.w].contains(key)
    }

    public static func main() {
        forgetLaunchingAgentSession()
        #if os(macOS)
        LaunchEnvironment.complete()
        CocoaOpenFiles.install()
        #endif
        // Before the session, which reads the wrap and line-number settings
        // out of it in its initialiser.
        AppSettings.configure(appName: "LavaEditor")
        let instanceLock = EditorInstanceLock(directory: AppSettings.directoryURL)
        defer { instanceLock.release() }
        FontCatalog.prewarm()

        // The windowed renderer changes directory to load its assets.
        let launchDirectory = URL(fileURLWithPath: FileManager.default.currentDirectoryPath,
                                  isDirectory: true)
        var arguments = Array(CommandLine.arguments.dropFirst())
        let reloadToken = WindowReload.takeToken(from: &arguments)
        let startEmpty = arguments.contains("--empty") || arguments.contains("--new-window")
        arguments.removeAll { $0 == "--empty" || $0 == "--new-window" }
        let windowReload = WindowReload(launchDirectory: launchDirectory, arguments: arguments)
        var seam = WorkspaceSeam.local
        var title = "LavaEditor"
        #if canImport(LavaEditorRemote)
        // Before the window, which needs to know whose folder it shows.
        let remote = RemoteLaunch.connect(&arguments)
        if let remote {
            seam = remote.seam
            title = "LavaEditor — \(remote.seam.host ?? remote.workspace.hostName)"
        }
        #endif
        if !LavaHost.isClient { Theme.current = .paper }
        let workspaceName = LavaHost.workspace()?.name
        guard let editor = LavaHost.open(title: title, width: 1040, height: 640) else { exit(1) }
        LavaHost.setMinimumSize(editor: editor, width: 480, height: 280)
        #if os(macOS)
        // What Finder started the app with, which arrived as the window opened.
        arguments += CocoaOpenFiles.takePending().map(\.path)
        #endif

        let session = EditorSession(editor: editor, seam: seam, workspaceName: workspaceName)
        let fontDialog = EditorFontDialog()
        session.skipEmptyImplicitCheckpoint = startEmpty || !instanceLock.isFirstInstance
        if let reloadToken, let state = try? WindowReload.readState(reloadToken) {
            session.workspaceURL = state.workspace
            session.applySession(state.snapshot, revealActive: true,
                                 agentLayout: state.agents ?? AgentTabLayout(tabs: [], active: nil))
        } else {
            if !session.isRemote && !startEmpty && instanceLock.isFirstInstance
                && session.shouldRestorePreviousSession(forArguments: arguments, relativeTo: launchDirectory)
            {
                session.restoreSession()
            }
            session.openArguments(arguments, relativeTo: launchDirectory)
            if reloadToken != nil { session.notice = "Could not restore the reloaded window's session." }
        }
        #if canImport(LavaEditorRemote)
        if let remote { RemoteLaunch.watch(remote, session: session) }
        #endif

        // The saved selection is applied when the document editor mounts.
        // Its keyboard target exists after that first frame.
        FrameTasks.after {
            guard FocusManager.focusedID == nil, session.pendingWorkspace == nil,
                  session.active.preview == nil, !session.active.showsPicture,
                  session.visibleDiff == nil else { return }
            session.controller.focus()
        }

        #if os(macOS)
        CocoaOpenFiles.onOpen { urls in
            // They are this Mac's, and the window shows another machine's.
            guard !session.isRemote else {
                session.notice = "This window shows a remote folder. Open local files in another window."
                return
            }
            session.openArguments(urls.map(\.path), relativeTo: launchDirectory)
        }
        #endif

        session.onConfirmExit = { action in
            switch action {
            case .quit:
                editor.requestClose()
            case .reload:
                windowReload.request(session: session, editor: editor, force: true)
            }
        }
        WindowBridge.shouldClose = {
            if session.hasUnsavedWork {
                session.pendingExit = .quit
                return false
            }
            return true
        }
        session.commandMenu = {
            menuBar(session: session, fontDialog: fontDialog, editor: editor, windowReload: windowReload)
        }

        LavaHost.run(
            editor: editor,
            menu: session.commandMenu,
            onRawKey: { event in
                // `:registers` stays up until the next key, as Vim's "Press
                // ENTER" does: Enter, Escape and Space only close it; any other
                // key closes it and goes on to do what it does.
                if session.vimRegisterListing != nil, event.x > 0 {
                    session.vimRegisterListing = nil
                    if [KeyCode.enter, KeyCode.escape, KeyCode.space].contains(event.button) {
                        LavaApp.suppressRawKeyText()
                        return true
                    }
                }
                if session.handleSidebarWindowChord(event) { return true }
                let handledBlame = session.handleBlameKey(event)
                let noModal = session.pendingWorkspace == nil && session.pendingExit == nil && session.deletedDocument == nil
                if noModal, session.handleAlternateLeader(event) { return true }
                if noModal, session.handleKeyChord(event) { return true }
                // Vim's Ctrl keys come before the menu shortcuts they share
                // (Ctrl+O is Open, Ctrl+A Select All, Ctrl+I inline chat…) —
                // in Normal and Visual mode, and on the command line its
                // editing keys. Insert mode keeps the editor's; a key Vim
                // does not take still reaches the menu.
                if noModal, event.x > 0,
                   Int32(event.y) & (KeyMods.control | KeyMods.shift | KeyMods.alt | KeyMods.superKey) == KeyMods.control,
                   session.vimEnabled, session.vimEditorFocused,
                   Self.vimTakes(event.button, status: session.vimStatus),
                   FocusManager.handle(KeyEvent(key: event.button, mods: Int32(event.y))) {
                    LavaApp.suppressRawKeyText()
                    return true
                }
                // Take these even at the end of history: a disabled menu item
                // would pass the arrow on to the editor and move the caret.
                if noModal, Int32(event.y) & (KeyMods.alt | KeyMods.control | KeyMods.shift | KeyMods.superKey) == KeyMods.alt,
                   event.button == KeyCode.left || event.button == KeyCode.right {
                    if event.x > 0 { session.navigateHistory(forward: event.button == KeyCode.right) }
                    return true
                }
                if noModal, event.x > 0, KeyMods.controlShift(Int32(event.y)) {
                    let command: EditorSession.WindowZoom? = switch event.button {
                    case KeyCode.kpAdd: .increase
                    case KeyCode.kpSub: .decrease
                    case KeyCode.kp0: .reset
                    default: nil
                    }
                    if let command {
                        session.zoomWindow(command)
                        LavaApp.suppressRawKeyText()
                        return true
                    }
                }
                if handledBlame { return true }
                // Escape in the chat's field closes the chat, wherever the
                // field's own handling would have sent it.
                if let chat = session.inlineChat, chat.inputFocused, noModal,
                   event.button == KeyCode.escape {
                    if event.x > 0 { session.closeInlineChat() }
                    return true
                }
                guard session.pendingWorkspace != nil else { return false }
                if event.x > 0, event.button == KeyCode.escape {
                    session.pendingWorkspace = nil
                }
                return true
            },
            makeRoot: {
                let appearance = EditorAppearance(theme: Theme.current, scale: session.windowScale.multiplier)
                return EditorWorkspaceWindow(session: session, appearance: appearance, fontDialog: fontDialog)
                    .theme(appearance.theme)
            }
        )
    }

    /// The menu bar, which is also every command the palette (Alt+X) offers:
    /// it builds this again each time it opens, so a command is enabled
    /// there exactly when it is in the menu.
    static func menuBar(session: EditorSession, fontDialog: EditorFontDialog, editor: Editor,
                        windowReload: WindowReload) -> MenuBar {
        var bar = MenuBar {
            Menu("Editor", id: "app") {
                MenuItem("About LavaEditor", id: "app.about") {
                    FileHandle.standardError.write(
                        Data("LavaEditor · a plain text editor built on LavaUI\n".utf8)
                    )
                }
                MenuSeparator()
                MenuItem("Choose Font…", id: "app.choose-font") {
                    fontDialog.present(for: session)
                }
                Menu("Profile", id: "app.profile") {
                    for profile in session.profiles.entries {
                        MenuItem(profile.name, id: "app.profile.\(profile.name)", isChecked: profile.name == session.profile.name) {
                            session.selectProfile(profile.name)
                        }
                    }
                    MenuSeparator()
                    MenuItem("Configure Profiles…", id: "app.configure-profiles", isEnabled: !session.isRemote) { session.configureProfiles() }
                }
                MenuItem("Open User Settings", id: "app.user-settings") { session.openUserSettings() }
                MenuItem("Open Folder Settings", id: "app.folder-settings",
                         isEnabled: session.project != nil || session.workspaceURL != nil) {
                    session.openFolderSettings()
                }
                MenuSeparator()
                MenuItem("Reload Window", id: "app.reload-window") {
                    session.requestExit(.reload)
                }
                MenuItem(
                    "Quit", id: "app.quit",
                    shortcut: KeyShortcut(KeyCode.q, .primary)
                ) {
                    session.requestExit(.quit)
                }
            }
            Menu("File", id: "file") {
                MenuItem(
                    "New", id: "file.new",
                    shortcut: KeyShortcut(KeyCode.n, .primary)
                ) { session.newDocument() }
                MenuItem(
                    "Open…", id: "file.open",
                    shortcut: KeyShortcut(KeyCode.o, .primary)
                ) { session.openFileDialog() }
                MenuItem("Find File…", id: "file.find-file") { session.showFindFile(.directory) }
                MenuItem("Find File in Project…", id: "file.find-project-file") { session.showFindFile(.project) }
                MenuItem(
                    "Open Folder…", id: "file.open-folder",
                    shortcut: KeyShortcut(KeyCode.o, [.primary, .shift])
                ) { session.openFolderDialog() }
                recentProjects(session, kind: .folder)
                MenuItem("Open Remote Folder…", id: "file.open-remote-folder") {
                    session.openRemoteFolderPrompt()
                }
                recentRemoteFolders(session)
                MenuItem("Open Workspace…", id: "file.open-workspace") {
                    session.openWorkspaceDialog()
                }
                recentProjects(session, kind: .workspace)
                MenuItem("Save Workspace As…", id: "file.save-workspace-as") {
                    session.saveWorkspaceAs()
                }
                MenuItem("Close Workspace", id: "file.close-workspace",
                         isEnabled: session.workspaceURL != nil) {
                    session.closeWorkspace()
                }
                Menu("Recent Files", id: "file.recent") {
                    if session.recentFiles.isEmpty {
                        MenuItem("No Recent Files", id: "file.recent.empty",
                                 isEnabled: false) {}
                    }
                    for (index, path) in session.recentFiles.enumerated() {
                        MenuItem(path, id: "file.recent.\(index)") {
                            session.open([URL(fileURLWithPath: path)])
                        }
                    }
                    MenuSeparator()
                    MenuItem("Clear Recent Files", id: "file.recent.clear",
                             isEnabled: !session.recentFiles.isEmpty) {
                        session.clearRecentFiles()
                    }
                }
                MenuSeparator()
                MenuItem(
                    "Save", id: "file.save",
                    shortcut: KeyShortcut(KeyCode.s, .primary),
                    isEnabled: session.active.saveUnavailable == nil
                ) { session.save() }
                MenuItem("Save All Buffers", id: "file.save-all", isEnabled: session.hasUnsavedWork) {
                    session.saveAllBuffers()
                }
                MenuItem(
                    "Save As…", id: "file.save-as",
                    shortcut: KeyShortcut(KeyCode.s, [.primary, .shift]),
                    isEnabled: session.active.saveUnavailable == nil
                ) { session.saveAs() }
                MenuItem("Revert File", id: "file.revert", isEnabled: session.canRevert) { session.revertFile() }
                MenuItem("Reload from Disk", id: "file.reload", isEnabled: session.active.url != nil) { session.reload() }
                // Not inside a workspace: the folder is part of it,
                // and closing it there was a workspace that saved
                // itself without one. Close Workspace is the way out,
                // and keeps the folder — VS Code draws the same line.
                if session.workspaceURL == nil {
                    MenuItem("Close Folder", id: "file.close-folder",
                             isEnabled: session.project != nil) { session.closeFolder() }
                }
                MenuSeparator()
                MenuItem(
                    "Close Tab", id: "file.close",
                    shortcut: KeyShortcut(KeyCode.w, .primary)
                ) { session.requestClose() }
                MenuItem("Kill All Buffers", id: "file.kill-all-buffers") {
                    session.requestCloseTabs(.all, from: session.activeIndex, includingPinned: true)
                }
                MenuItem("Kill Other Buffers", id: "file.kill-other-buffers", isEnabled: session.documents.count > 1) {
                    session.requestCloseTabs(.others, from: session.activeIndex, includingPinned: true)
                }
            }
            Menu("Search", id: "search") {
                MenuItem(
                    "Find…", id: "search.find",
                    shortcut: KeyShortcut(KeyCode.f, .primary),
                    isEnabled: session.active.preview == nil && !session.active.showsPicture
                ) { session.openFind(replace: false) }
                MenuItem(
                    "Find and Replace…", id: "search.replace",
                    shortcut: KeyShortcut(KeyCode.h, .primary),
                    isEnabled: session.active.saveUnavailable == nil && !session.active.showsPicture
                ) { session.openFind(replace: true) }
                MenuItem(
                    "Find Next", id: "search.next",
                    shortcut: KeyShortcut(KeyCode.g, .primary),
                    isEnabled: session.active.preview == nil && !session.active.showsPicture
                ) { session.findNext() }
                // Shift+F3 rather than Ctrl+Shift+G, which opens
                // Source Control — as both are in VS Code.
                MenuItem(
                    "Find Previous", id: "search.previous",
                    shortcut: KeyShortcut(KeyCode.f3, .shift),
                    isEnabled: session.active.preview == nil && !session.active.showsPicture
                ) { session.findPrevious() }
                MenuSeparator()
                MenuItem(
                    "Go to Line…", id: "search.goto",
                    shortcut: KeyShortcut(KeyCode.l, .primary),
                    isEnabled: session.active.preview == nil && !session.active.showsPicture
                ) { session.openGoto() }
            }
            Menu("Notes", id: "notes") {
                MenuItem("Find or Create Note…", id: "notes.find", isEnabled: !session.isRemote) { session.showNotes(.find) }
                MenuItem("Capture to Note…", id: "notes.capture", isEnabled: !session.isRemote) { session.showNotes(.capture) }
                MenuItem("Visit Note…", id: "notes.visit", isEnabled: !session.isRemote) { session.showNotes(.visit) }
                MenuItem("Open Random Note", id: "notes.random", isEnabled: !session.isRemote) { session.showNotes(.random) }
                MenuItem("Search Note Text…", id: "notes.search", isEnabled: !session.isRemote) { session.showNotes(.search) }
                MenuItem("Insert Note Link…", id: "notes.insert", isEnabled: !session.isRemote && session.active.saveUnavailable == nil && session.visibleDiff == nil) { session.showNotes(.insert) }
                MenuItem("Follow Note Link", id: "notes.follow", isEnabled: !session.isRemote) { session.showNotes(.follow) }
                MenuItem("Show Backlinks", id: "notes.backlinks", isEnabled: !session.isRemote) { session.showNotes(.backlinks) }
            }
            Menu("Assistant", id: "assistant") {
                MenuItem(
                    "Ask about These Lines", id: "assistant.inline-chat",
                    shortcut: KeyShortcut(KeyCode.i, .primary),
                    isEnabled: session.active.preview == nil && session.active.isLoaded && !session.active.showsPicture
                ) { session.openInlineChat() }
                MenuItem(
                    "Close Inline Chat", id: "assistant.close",
                    isEnabled: session.inlineChat != nil
                ) { session.closeInlineChat() }
                MenuItem("Stop Agent", id: "assistant.stop-agent",
                         isEnabled: session.activeAgentTerminal != nil) { session.stopActiveAgent() }
            }
            Menu("Git", id: "git") {
                MenuItem(
                    "Switch Branch or Worktree…", id: "git.switch",
                    isEnabled: session.project?.isInRepository == true
                ) { session.openBranchPicker() }
                // What Stash Changes on the Source Control panel put aside,
                // back: the newest stash, as `git stash pop --index`.
                MenuItem(
                    "Pop Stash", id: "git.stash-pop",
                    isEnabled: session.project?.isInRepository == true
                ) { session.popStash() }
                MenuSeparator()
                MenuItem(
                    session.visibleDiff == nil ? "Compare with HEAD" : "Close Comparison",
                    id: "git.compare-head",
                    shortcut: KeyShortcut(KeyCode.d, [.primary, .shift]),
                    isEnabled: session.active.preview == nil
                ) { session.compareWithHEAD() }
                MenuSeparator()
                MenuItem(
                    "Next Change", id: "git.next-change",
                    shortcut: KeyShortcut(KeyCode.f7, []),
                    isEnabled: session.visibleDiff != nil
                ) { session.stepDiff(forward: true) }
                MenuItem(
                    "Previous Change", id: "git.previous-change",
                    shortcut: KeyShortcut(KeyCode.f7, .shift),
                    isEnabled: session.visibleDiff != nil
                ) { session.stepDiff(forward: false) }
            }
            Menu("View", id: "view") {
                if session.active.isSVG, session.active.isLoaded {
                    MenuItem(session.active.showsSVGSource ? "Show SVG Preview" : "Show SVG Source",
                             id: "view.svg-source") { session.toggleSVGSource() }
                }
                MenuItem("Go Back", id: "view.go-back", shortcut: KeyShortcut(KeyCode.left, .option),
                         isEnabled: session.canNavigateBack) { session.navigateHistory(forward: false) }
                MenuItem("Go Forward", id: "view.go-forward", shortcut: KeyShortcut(KeyCode.right, .option),
                         isEnabled: session.canNavigateForward) { session.navigateHistory(forward: true) }
                MenuSeparator()
                MenuItem("Split Right", id: "view.split-right") { session.splitPane(.columns) }
                MenuItem("Split Down", id: "view.split-down") { session.splitPane(.rows) }
                MenuItem("Next Split", id: "view.next-split", isEnabled: session.isSplit) { session.focusNextPane() }
                MenuItem("Close Split", id: "view.close-split", isEnabled: session.isSplit) { session.closePane() }
                MenuItem("Close Other Splits", id: "view.only-split", isEnabled: session.isSplit) {
                    session.closeOtherPanes()
                }
                MenuSeparator()
                MenuItem("Zoom In", id: "view.zoom-in", shortcut: KeyShortcut(KeyCode.equal, [.primary, .shift])) {
                    session.zoomWindow(.increase)
                }
                MenuItem("Zoom Out", id: "view.zoom-out", shortcut: KeyShortcut(KeyCode.minus, [.primary, .shift])) {
                    session.zoomWindow(.decrease)
                }
                MenuItem("Actual Size", id: "view.zoom-reset", shortcut: KeyShortcut(KeyCode.key0, [.primary, .shift])) {
                    session.zoomWindow(.reset)
                }
                MenuItem("Reset Document Zoom", id: "view.reset-document-zoom",
                         shortcut: KeyShortcut(KeyCode.key0, .primary)) {
                    session.resetDocumentZoom()
                }
                MenuSeparator()
                // Alt+X, as in Emacs: every command in this bar by name.
                MenuItem(
                    "Run Command…", id: EditorSession.commandPaletteID,
                    shortcut: KeyShortcut(KeyCode.x, .option)
                ) { session.toggleCommandPalette() }
                MenuItem("Switch Buffer…", id: "view.switch-buffer") { session.openBufferPicker() }
                MenuItem("Previous Buffer", id: "view.previous-buffer", isEnabled: session.documents.count > 1) {
                    session.cycleBuffers(forward: false)
                }
                MenuItem("Next Buffer", id: "view.next-buffer", isEnabled: session.documents.count > 1) {
                    session.cycleBuffers(forward: true)
                }
                MenuSeparator()
                MenuItem(
                    "Toggle Sidebar", id: "view.sidebar",
                    shortcut: KeyShortcut(KeyCode.b, .primary)
                ) { session.toggleSidebar() }
                MenuItem("Toggle Tab Bar", id: "view.tabs", isChecked: session.showsTabs) {
                    session.showsTabs.toggle()
                }
                MenuItem(
                    "Explorer", id: "view.explorer",
                    shortcut: KeyShortcut(KeyCode.e, [.primary, .shift])
                ) { session.showSidebar(.explorer) }
                MenuItem(
                    "Search", id: "view.search",
                    shortcut: KeyShortcut(KeyCode.f, [.primary, .shift])
                ) { session.showProjectSearch() }
                MenuItem(
                    "Source Control", id: "view.source-control",
                    shortcut: KeyShortcut(KeyCode.g, [.primary, .shift])
                ) { session.showSidebar(.sourceControl) }
                MenuItem(
                    "Problems", id: "view.problems",
                    shortcut: KeyShortcut(KeyCode.m, [.primary, .shift])
                ) { session.toggleProblems() }
                MenuItem("Extension Log", id: "view.extension-log") { session.showExtensionLog() }
                MenuItem("Output", id: "view.extension-output") { session.showExtensionOutput() }
                Menu("Language Servers", id: "view.language-servers") {
                    MenuItem("Show Language Server Logs", id: "view.language-servers.logs") {
                        session.showLanguageServerLogs()
                    }
                    MenuItem("Restart Language Server for This File", id: "view.language-servers.restart-active",
                             isEnabled: session.languageServers.server(for: session.active.id) != nil) {
                        session.restartLanguageServerForActiveTab()
                    }
                    MenuItem("Reset Index for This File's Server", id: "view.language-servers.reset-active",
                             isEnabled: session.languageServers.server(for: session.active.id) != nil) {
                        session.resetLanguageServerForActiveTab()
                    }
                    MenuItem("Restart All Language Servers", id: "view.language-servers.restart") {
                        session.languageServers.restart()
                    }
                    MenuItem("Stop All Language Servers", id: "view.language-servers.stop",
                             isEnabled: !session.languageServers.running.isEmpty) {
                        session.languageServers.stop()
                    }
                    MenuSeparator()
                    MenuItem("Cache Colours for Whole Project", id: "view.language-servers.cache-project") {
                        session.cacheProjectColours()
                    }
                    MenuItem("Clear Colour Cache", id: "view.language-servers.clear-cache") {
                        session.languageServers.clearColourCache()
                    }
                    MenuItem("Reset All Caches and Indexes, then Restart", id: "view.language-servers.reset") {
                        session.resetLanguageServerCaches()
                    }
                }
                MenuItem(
                    "Terminal", id: "view.terminal",
                    shortcut: KeyShortcut(KeyCode.graveAccent, .primary)
                ) { session.toggleTerminal() }
                MenuItem(
                    "Toggle Panel", id: "view.panel",
                    shortcut: KeyShortcut(KeyCode.j, .primary)
                ) { session.toggleTerminal() }
                MenuItem(
                    "New Terminal", id: "view.new-terminal",
                    shortcut: KeyShortcut(KeyCode.graveAccent, [.primary, .shift])
                ) { session.newTerminal() }
                MenuItem("Refresh Folder", id: "view.refresh-folder",
                         isEnabled: session.project != nil) { session.project?.refresh() }
                MenuItem("Toggle Inline Blame", id: "view.inline-blame", isChecked: session.blame.enabled) {
                    session.toggleInlineBlame()
                }
                MenuItem("Toggle Eldoc Mode", id: "view.eldoc", isChecked: session.eldocMode) {
                    session.eldocMode.toggle()
                }
                MenuItem("Toggle Vim Mode", id: "view.vim-mode", isChecked: session.vimEnabled) {
                    session.vimEnabled.toggle()
                }
                MenuItem("Toggle Soft Wrap", id: "view.wrap", isChecked: session.wraps) {
                    session.wraps.toggle()
                }
                MenuItem("Toggle Line Numbers", id: "view.line-numbers", isChecked: session.showLineNumbers) {
                    session.showLineNumbers.toggle()
                }
                MenuItem("Toggle Changed-Line Highlight", id: "view.change-fills",
                         isChecked: session.highlightsChangedLines) {
                    session.highlightsChangedLines.toggle()
                }
            }
        }
        // An extension's shortcut gives way to the editor's own: the
        // Extensions menu comes before Search, Git and View, and the first
        // match in the bar is the one a key runs.
        let taken = Set(bar.menus.flatMap(Self.shortcuts(in:)))
        bar.menus.insert(Self.extensionsMenu(session: session, taken: taken), at: min(2, bar.menus.count))
        return bar
    }

    private static func extensionsMenu(session: EditorSession, taken: Set<KeyShortcut>) -> Menu {
        Menu("Extensions", id: "extensions") {
            for installed in session.matchingExtensionCommands {
                MenuItem(installed.command.title, id: installed.menuID,
                         shortcut: installed.command.keyShortcut.flatMap { taken.contains($0) ? nil : $0 },
                         isEnabled: !session.extensionRunning
                            && (installed.command.kind == .command || session.active.saveUnavailable == nil)) {
                    session.runExtension(installed)
                }
            }
            MenuItem("Manage Extensions…", id: "extensions.manage",
                     shortcut: KeyShortcut(KeyCode.x, [.primary, .shift])) {
                session.openExtensionManager()
            }
            MenuItem("Reload Extensions", id: "extensions.reload") {
                session.reloadExtensions()
            }
            MenuItem("Show Extension Log", id: "extensions.log") {
                session.showExtensionLog()
            }
        }
    }

    private static func shortcuts(in menu: Menu) -> [KeyShortcut] {
        menu.content.flatMap { content -> [KeyShortcut] in
            switch content {
            case .item(let item): return item.shortcut.map { [$0] } ?? []
            case .submenu(let menu): return shortcuts(in: menu)
            case .separator: return []
            }
        }
    }

    /// Each opens in a new window, as Open Remote Folder… does.
    private static func recentRemoteFolders(_ session: EditorSession) -> Menu {
        let id = "file.recent-remote"
        let folders = RemoteFolders.load()
        return Menu("Open Recent Remote Folder", id: id) {
            if folders.isEmpty {
                MenuItem("No Recent Remote Folders", id: "\(id).empty", isEnabled: false) {}
            }
            for (index, folder) in folders.enumerated() {
                MenuItem(folder.label, id: "\(id).\(index)") {
                    session.openRemoteFolder(folder)
                }
            }
            MenuSeparator()
            MenuItem("Clear Recent Remote Folders", id: "\(id).clear", isEnabled: !folders.isEmpty) {
                RemoteFolders.clear()
            }
        }
    }

    private static func recentProjects(_ session: EditorSession, kind: RecentProjectKind) -> Menu {
        let noun = kind == .folder ? "Folder" : "Workspace"
        let id = kind == .folder ? "file.recent-folders" : "file.recent-workspaces"
        let paths = session.visibleRecentPaths(kind)
        return Menu("Open Recent \(noun)", id: id) {
            if paths.isEmpty {
                MenuItem("No Recent \(noun)s", id: "\(id).empty", isEnabled: false) {}
            }
            for (index, path) in paths.enumerated() {
                MenuItem(path, id: "\(id).\(index)") {
                    let url = URL(fileURLWithPath: path)
                    switch kind {
                    case .folder: session.openFolder(url)
                    case .workspace: session.openWorkspace(url)
                    }
                }
            }
            MenuSeparator()
            MenuItem("Clear Recent \(noun)s", id: "\(id).clear",
                     isEnabled: !(session.recentProjectPaths[kind] ?? []).isEmpty) {
                session.clearRecentProjectPaths(kind)
            }
        }
    }
}

/// Started from inside a Claude Code session — its shell tool, a `!`
/// command — the editor inherits that session's identity: its id, the token
/// for its messaging socket, and the mark of being its child. Everything the
/// editor starts would inherit it in turn, so a `claude` typed into the
/// terminal panel believed it was a sub-session of that one, did not
/// register as a session of its own (`claude agents` never listed it, which
/// the Agents view and the inline chat rely on to tell a running session
/// from a stopped one), and held another session's token besides.
///
/// Only what ties a process to one running session goes; settings that
/// apply to every session (`CLAUDE_CONFIG_DIR`, the user's own `CLAUDE_*`
/// preferences) stay.
private func forgetLaunchingAgentSession() {
    for (key, _) in ProcessInfo.processInfo.environment
    where key == "CLAUDECODE" || key == "CLAUDE_PID" || key == "CLAUDE_EFFORT" || key.hasPrefix("CLAUDE_CODE_") {
        unsetenv(key)
    }
}
