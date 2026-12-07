import Foundation
import LavaGitCore
import LavaLSPCore
import LavaDiffCore
import LavaEditorSettings
import LavaProjectCore
import LavaTermCore
import LavaTerminal
import LavaText
import LavaUI
import Observation

/// What the find bar is doing.
///
/// Separate from the session because it is one coherent thing with its own
/// lifecycle — opened, typed into, closed — and because `TextSearch` holds
/// offsets into a buffer, so everything that can invalidate them wants to be
/// visible in one place.
struct FindState {
    var isOpen = false
    var showsReplace = false
    var query = ""
    var replacement = ""
    var caseSensitive = false
    var search = TextSearch()
    var hasRevealedMatch = false

    /// Buffer the offsets in `search` were found in. `TextSearch` holds no
    /// reference to the text on purpose, so this is what stops a stale match
    /// from being navigated to after an edit moved it.
    var searchedRevision = 0
}

/// Documents, chrome, and every action the menu can take.
///
/// Menu closures live outside the view tree, so they cannot capture `@State`
/// — those are value copies. An `@Observable` class is the join: the menu
/// mutates the same instance the view reads.
@Observable
final class EditorSession {
    /// Never empty. Closing the last document leaves a fresh empty one rather
    /// than a window with nothing in it, which is what lets `active` be
    /// non-optional everywhere else.
    var documents: [EditorDocument] = [] {
        // Every edit, save, reload and close passes through here, which is the
        // one place project search can hear about all of them. It debounces.
        didSet {
            syncPanesWithDocuments(from: oldValue)
            dismissBlameCard()
            refreshActivePreview()
            projectSearch.buffersChanged()
            scheduleLanguageSync()
            rewatchDocumentFolders()
            if documents.contains(where: { $0.diff != nil }) { scheduleDiffRefresh() }
            if documents.count < oldValue.count || documents.first?.id != oldValue.first?.id {
                pruneEditorStates()
            }
        }
    }
    // Only the availability of a command is visible in the interface.
    @ObservationIgnored private var backLocations: [NavigationLocation] = [] {
        didSet { if canNavigateBack == backLocations.isEmpty { canNavigateBack = !backLocations.isEmpty } }
    }
    @ObservationIgnored private var forwardLocations: [NavigationLocation] = [] {
        didSet { if canNavigateForward == forwardLocations.isEmpty { canNavigateForward = !forwardLocations.isEmpty } }
    }
    private(set) var canNavigateBack = false
    private(set) var canNavigateForward = false

    var activeIndex = 0 {
        // The tab in front is the one whose highlighting a server is asked for.
        didSet {
            // Whatever moved it, it is the focused pane's tab in front now.
            syncFocusedPaneActive()
            guard activeIndex != oldValue else { return }
            refreshActivePreview()
            focusActiveAgentTerminal()
            dismissHover()
            completion = nil
            updateWhichKey(pending: "")
            scheduleLanguageSync()
        }
    }

    private(set) var recentFiles: [String] = Array(
        (AppSettings.value(forKey: "recentFiles", as: [String].self) ?? []).prefix(10)
    )

    var recentProjectPaths: [RecentProjectKind: [String]] = [:]
    /// The workspace this window is, if any. Remembered across launches, so
    /// a window that was a workspace comes back as one — without that, the
    /// next launch restored the implicit session and the workspace was only
    /// reachable through Open Recent.
    var workspaceURL: URL? {
        didSet {
            if !isRemote { AppSettings.set(workspaceURL?.path ?? "", forKey: "lastWorkspace") }
            if oldValue != workspaceURL { scheduleSettingsReload() }
        }
    }
    var pendingWorkspace: WorkspaceOpening?
    @ObservationIgnored var tracksAgentTabs = false
    let detachedAgents: DetachedAgents?
    @ObservationIgnored var hasCheckpointed = false
    /// Set for secondary editor windows that started clean because another
    /// instance was already running, so an untouched empty window does not
    /// overwrite the saved implicit session.
    @ObservationIgnored var skipEmptyImplicitCheckpoint = false

    let projectSearch = SearchPanelModel()
    var find = FindState()
    var findQueryFocused = false
    /// Open, and what the user has typed into it, for `Go to Line`.
    var gotoOpen = false
    var gotoLine = ""
    var gotoFocused = false

    /// Installed extensions; see `ExtensionCatalog`.
    var extensions = ExtensionCatalog.discover(isEnabled: EditorSession.globallyEnabledExtensions())
    /// Which extensions are on, globally and per workspace, as last read
    /// from `editor-extensions.json`; see `EditorSession+ExtensionEnablement`.
    @ObservationIgnored var extensionEnablement = ExtensionEnablement()
    /// What extensions' models set for language servers
    /// (`ModelEditor.configureServer`): by server name, then extension id.
    /// For the folder in `serverOverlayRoot` only, and never saved: a model
    /// sets them again when it starts.
    @ObservationIgnored var serverOverlays: [String: [String: LanguageServerOverlay]] = [:]
    @ObservationIgnored var serverOverlayRoot: String?
    /// Extensions' output channels, for the panel's Output view.
    let extensionOutput = ExtensionOutput()
    /// Fold and size state of each `sidebarContainer`'s sections.
    @ObservationIgnored var sidebarContainerSections: [String: SidebarSections] = [:]
    /// A preview opened beside the editor (right pane), refreshed live as its
    /// source document is edited.
    var sidePreview: DocumentPreview?
    var sidePreviewFraction: Float = 0.55
    var extensionRunning = false
    /// Terminal tabs the editor opened with `claude attach`, by session id,
    /// to type into again. See `deliver(_:toRunning:in:done:)`.
    @ObservationIgnored var attachedTerminals: [String: TerminalSession] = [:]
    /// The Agents view's rows. See `AgentsModel`.
    let agents = AgentsModel()
    var agentLaunch: AgentLaunch?
    /// Ctrl+I's box between lines, while it is open. See `InlineChat`.
    var inlineChat: InlineChat?
    /// Where the editor drew the box's gap. Always the same object: the
    /// editor's zone wrapper stays in the tree whether a chat is open or not.
    @ObservationIgnored let chatAnchor = EditorZoneAnchor(line: 0)
    /// Git → Switch Branch or Worktree…, while it is up. See `BranchPicker`.
    var branchPicker: BranchPicker?
    /// The diff view's old side's share of its width, remembered across
    /// comparisons and launches. Written when a drag of the divider ends.
    var diffFraction: Float = Float(AppSettings.double(forKey: "diffFraction") ?? 0.5) {
        didSet { if diffFraction != oldValue { AppSettings.set(Double(diffFraction), forKey: "diffFraction") } }
    }
    /// Alt+X's list of commands, while it is up. See `CommandPalette`.
    var profileDraft: EditorProfileDraft?
    var profiles = EditorProfiles.defaults
    var profile = EditorProfiles.defaults.entries[0]
    var orgNotes: OrgNotesPicker?
    var commandPalette: CommandPalette?
    /// Extensions → Manage Extensions…, while it is open.
    var extensionManager: ExtensionManager?
    /// What the settings files' own language server reads (`SettingsServer`).
    @ObservationIgnored let settingsServerContext = SettingsServerContextBox(
        userFile: AppSettings.directoryURL.appendingPathComponent("editor.json"))
    /// File → Open Remote Folder…'s minibuffer, while it is up.
    var remoteOpening: RemoteOpening?
    /// For a remote window: whether its host is answering. The status bar
    /// says so beside the host's name.
    var remoteStatus: RemoteStatus = .connected
    let findFile = FindFileState()
    /// The menu bar's builder, which is where the palette's commands come
    /// from. Set by the app before it runs.
    @ObservationIgnored var commandMenu: () -> MenuBar = { MenuBar(menus: []) }
    @ObservationIgnored var switchingBranch = false
    var lineActions: [Int: [EditorLineAction]] = [:]
    var actionSnapshot: (document: Int, revision: Int, path: String, text: String)?
    var actionGeneration: UInt64 = 0
    @ObservationIgnored var discoveryTimer: DispatchWorkItem?
    var scanningActions = false
    /// `currentLineActions` for a revision the last answer is behind.
    @ObservationIgnored var shiftedLineActions: (revision: Int, actions: [Int: [EditorLineAction]])?
    var runningLineAction = false
    /// One line under the toolbar. Not a toast: a write that failed should
    /// still be readable a minute later.
    let vimRegisters = VimRegisters()
    @ObservationIgnored var vimMarks: [Character: EditorVimMark] = [:]
    var vimStatus = VimEditing.Mode.normal.rawValue
    /// Vim's last message — an unmatched pattern, a read-only target — shown
    /// on the command line until the next command, as Vim does.
    var vimMessage: String?
    /// The register `q` is recording into, for "recording @a" in the status bar.
    var vimRecording: Character?
    /// `:registers`, shown over the command line until the next key.
    var vimRegisterListing: [VimRegisterLine]?
    /// Doom-style which-key popup shown after a brief pause on a pending prefix.
    var whichKey: WhichKeyPage?
    @ObservationIgnored var whichKeyTimer: DispatchWorkItem?
    @ObservationIgnored var whichKeyPending = ""
    @ObservationIgnored var alternateLeader = ""
    static let whichKeyDelay: TimeInterval = 0.85

    func updateWhichKey(pending: String, immediate: Bool = false) {
        whichKeyTimer?.cancel()
        whichKeyTimer = nil
        guard !pending.isEmpty,
              let page = WhichKeyCatalog.page(for: pending, includeNotes: !isRemote)
        else {
            whichKeyPending = ""
            alternateLeader = ""
            if whichKey != nil { whichKey = nil }
            return
        }
        whichKeyPending = pending
        if immediate || whichKey != nil {
            if whichKey != page { whichKey = page }
            return
        }
        let expected = pending
        let owner = LanguageSessionRef(self)
        let work = DispatchWorkItem {
            MainQueue.async {
                guard let session = owner.session, session.whichKeyPending == expected else { return }
                session.whichKey = page
            }
        }
        whichKeyTimer = work
        DispatchQueue.global(qos: .userInteractive).asyncAfter(
            deadline: .now() + Self.whichKeyDelay, execute: work
        )
    }

    func dismissWhichKey() {
        guard !whichKeyPending.isEmpty else { return }
        updateWhichKey(pending: "")
        if let diff = visibleDiff {
            diff.oldController.cancelPendingVimInput()
            diff.newController.cancelPendingVimInput()
        } else {
            controller.cancelPendingVimInput()
        }
    }

    var vimEditorFocused: Bool {
        if let diff = visibleDiff { return diff.oldController.isFocused || diff.newController.isFocused }
        return controller.isFocused
    }
    var cursorBlink: Bool { editorPreferences.cursorBlink }
    var vimEnabled: Bool {
        get { EditorToggle.vimMode.value(in: editorPreferences) }
        set { setEditorSetting(.vimMode, to: newValue) }
    }
    var notice: String?

    /// A close the user has to confirm, because the document has unsaved
    /// changes. Holds the document's id rather than its index — the array can
    /// move underneath a pending question.
    private(set) var pendingClose: Int?
    /// A save refused because another program wrote the file since this
    /// buffer last matched it, waiting for the user to say which copy wins.
    /// A document id, as `pendingClose` is. See `EditorSession+DiskChanges`.
    var saveConflict: Int?
    /// Open documents whose files were deleted on disk outside the editor,
    /// waiting for the user to keep or close each tab. Document ids, in the
    /// order noticed (the active tab first when several go at once).
    var pendingDeleted: [Int] = []
    /// A window close or reload held back because buffers have unsaved edits.
    var pendingExit: PendingExit?
    /// Performs the actual close or reload once confirmed (or immediately when
    /// there is no unsaved work). Wired by `LavaEditorApp`.
    @ObservationIgnored var onConfirmExit: ((PendingExit) -> Void)?
    @ObservationIgnored let documentWatch = DocumentWatch()
    private var closeQueue: [(id: Int, includingPinned: Bool)] = []
    private var retainedBufferAfterClose: Int?

    /// Bumped on every edit. `FindState.searchedRevision` compares against it.
    var revision = 0

    var wraps: Bool {
        get { EditorToggle.wordWrap.value(in: editorPreferences) }
        set { setEditorSetting(.wordWrap, to: newValue) }
    }
    var showLineNumbers: Bool {
        get { EditorToggle.lineNumbers.value(in: editorPreferences) }
        set { setEditorSetting(.lineNumbers, to: newValue) }
    }
    private var editorPreferences = EditorPreferences.defaults
    @ObservationIgnored let settingsFiles = EditorSettingsFiles()
    let languageServers = LanguageServers()
    @ObservationIgnored var languageSyncScheduled = false
    /// The hover card on screen, and the character the pointer rests on.
    var hoverCard: EditorHoverCard?
    @ObservationIgnored var hoverSource: HoverSource?
    @ObservationIgnored var hoverGeneration = 0
    @ObservationIgnored var hoverDelay: DispatchWorkItem?
    var eldocMode: Bool {
        get { editorPreferences.eldocMode }
        set { setEditorSetting(.eldocMode, to: newValue) }
    }
    /// The completion list, and a counter that retires stale requests.
    var completion: CompletionSession?
    @ObservationIgnored var completionGeneration = 0
    /// Set while a completion is being inserted, so the edit it makes is not
    /// taken for typing.
    @ObservationIgnored var insertingCompletion = false

    private(set) var fonts: EditorFonts
    @ObservationIgnored private var chromeFonts: [Int: EditorFonts] = [:]
    @ObservationIgnored private var fontPreferences: DocumentFontPreferences?
    @ObservationIgnored var fontSettingsWarning: String?
    private static let windowZoomLevels: [Float] = [0.75, 0.9, 1, 1.1, 1.25, 1.5, 1.75, 2]
    private(set) var windowScale: ContentScale
    /// In chooser units, before window zoom is applied.
    private var documentZoomSize: Int?
    private var zoomedDocument: (regular: UIFont, bold: UIFont?, italic: UIFont?, boldItalic: UIFont?)?
    var documentFont: UIFont? { zoomedDocument?.regular ?? fonts.document }
    var documentBoldFont: UIFont? { zoomedDocument == nil ? fonts.documentBold : zoomedDocument?.bold }
    var documentItalicFont: UIFont? { zoomedDocument == nil ? fonts.documentItalic : zoomedDocument?.italic }
    var documentBoldItalicFont: UIFont? { zoomedDocument == nil ? fonts.documentBoldItalic : zoomedDocument?.boldItalic }
    var documentIndentation: EditorIndentationFormat { indentationFormat(for: active) }

    /// What a diff's sides are indented with: its document's, when it has
    /// one open — a tab's width is how the file is displayed, read-only or
    /// not — and otherwise what the settings say for the file's language.
    func indentationFormat(for diff: DiffModel) -> EditorIndentationFormat {
        if let id = diff.documentID, let document = documents.first(where: { $0.id == id }) {
            return indentationFormat(for: document)
        }
        let language = Language.of(diff.url)
        let preferences = editorPreferences.indentation(for: language.indentationLanguageID(for: diff.url))
        return .init(tabSize: preferences.tabSize, insertSpaces: preferences.insertSpaces)
    }

    func indentationFormat(for document: EditorDocument) -> EditorIndentationFormat {
        let preferences = editorPreferences.indentation(for: document.language.indentationLanguageID(for: document.url))
        var tabSize = preferences.tabSize
        var insertSpaces = preferences.insertSpaces
        // The settings are a default for files that have no style yet.
        if editorPreferences.detectIndentation, let detected = document.detectedIndentation {
            insertSpaces = detected.insertSpaces
            tabSize = detected.tabSize ?? tabSize
        }
        if document.requiresTabs { insertSpaces = false }
        return .init(tabSize: tabSize, insertSpaces: insertSpaces)
    }

    private struct DocumentTabFontKey: Hashable {
        let font: String
        let columns: Int
    }

    @ObservationIgnored private var documentTabFonts: [DocumentTabFontKey: UIFont] = [:]

    func documentFont(tabSize: Int) -> UIFont? {
        let font = documentFont ?? FontStore.default
        guard tabSize != UIFont.tabColumns, let font, let editor = fontEditor else { return font }
        let key = DocumentTabFontKey(font: font.identity, columns: tabSize)
        if let cached = documentTabFonts[key] { return cached }
        guard let configured = resizedDocumentFont(font, size: font.pixelSize, editor: editor, tabColumns: tabSize)
        else { return font }
        if documentTabFonts.count >= 16 { documentTabFonts.removeAll(keepingCapacity: true) }
        documentTabFonts[key] = configured
        return configured
    }
    @ObservationIgnored private weak var fontEditor: Editor?
    /// The engine images are decoded into — file-type icons in a canvas
    /// paint need it, and have no view of their own to ask.
    var imageEditor: Editor? { fontEditor }
    @ObservationIgnored let orgProjection = OrgProjectionSource()
    @ObservationIgnored let markdownProjection = MarkdownProjectionSource()
    var orgFoldedHeaders: [Int: Set<Int>] = [:]
    @ObservationIgnored private var zoomFonts: [Int: (regular: UIFont, bold: UIFont?, italic: UIFont?, boldItalic: UIFont?)] = [:]

    var currentProjectionSource: RowProjectionSource? {
        switch active.language {
        case .org: return orgProjection
        case .markdown: return markdownProjection
        default: return nil
        }
    }

    var currentFoldedLines: [Range<Int>] {
        guard let headers = orgFoldedHeaders[active.id], !headers.isEmpty else { return [] }
        switch active.language {
        case .org:
            return OrgActions.foldedLineRanges(in: active.text, foldedHeaders: headers)
        case .markdown:
            return MarkdownActions.foldedLineRanges(in: active.text, foldedHeaders: headers)
        default:
            return []
        }
    }

    @discardableResult
    func toggleOrgFold(atLine line: Int) -> Bool {
        guard active.language == .org || active.language == .markdown else { return false }
        var headers = orgFoldedHeaders[active.id] ?? []
        if headers.contains(line) {
            headers.remove(line)
            orgFoldedHeaders[active.id] = headers.isEmpty ? nil : headers
            return true
        }
        let foldable: Range<Int>? = active.language == .org
            ? OrgActions.foldableRange(in: active.text, atLine: line)
            : MarkdownActions.foldableRange(in: active.text, atLine: line)
        guard foldable != nil else { return false }
        headers.insert(line)
        orgFoldedHeaders[active.id] = headers
        return true
    }

    @discardableResult
    func cycleOrgGlobalFolds() -> Bool {
        guard active.language == .org || active.language == .markdown else { return false }
        let existing = orgFoldedHeaders[active.id] ?? []
        if !existing.isEmpty {
            orgFoldedHeaders[active.id] = nil
            return true
        }
        let top = active.language == .org
            ? OrgActions.topLevelFoldHeaders(in: active.text)
            : MarkdownActions.topLevelFoldHeaders(in: active.text)
        guard !top.isEmpty else { return false }
        orgFoldedHeaders[active.id] = Set(top)
        return true
    }
    @ObservationIgnored private var zoomRemainder: Float = 0

    /// The window's editor panes, and how they are arranged. One pane until
    /// something splits it; see `EditorPanes.swift` and `EditorSession+Panes`.
    var panes: [EditorPane] = [EditorPane(id: 0, tabIDs: [], activeID: -1)]
    var paneLayout: PaneLayout = .pane(0)
    var focusedPaneID = 0
    /// Where each split's divider is, by split id.
    var paneFractions: [Int: Float] = [:]
    /// Each pane's frame from the last layout, for `Ctrl+W h j k l`.
    @ObservationIgnored var paneFrames: [Int: CanvasFrame] = [:]
    @ObservationIgnored var nextPaneID = 1
    /// Panes by when they last had the focus, latest first: what
    /// `Ctrl+W h j k l` picks between two panes equally in the way.
    @ObservationIgnored var recentPanes: [Int] = []
    /// `Ctrl+W` pressed in the file tree or Source Control list, waiting
    /// for the key that says where to (`handleSidebarWindowChord`).
    @ObservationIgnored var sidebarWindowChord = false

    var focusedPane: EditorPane { panes.first { $0.id == focusedPaneID } ?? panes[0] }
    /// The focused pane's editor: what every command acts on.
    var controller: EditorController { focusedPane.controller }
    private var nextID = 1

    /// The terminals under the editor. See `TerminalPanel`.
    let terminal = TerminalPanel()
    /// The Problems view in the same panel. See `ProblemsModel`.
    let problems = ProblemsModel()
    /// What extensions wrote, the panel's third view. See `ExtensionLog`.
    let extensionLog = ExtensionLog(files: .standard)
    @ObservationIgnored let extensionFiles = ExtensionFiles()
    /// Runs the kinds a `model.wasm` serves; set up with the watcher.
    @ObservationIgnored var modelCommands: ModelCommands?

    /// Undo history, caret and selection per document, so switching tabs or
    /// opening a comparison does not throw them away. Keyed by document id.
    @ObservationIgnored let editorStates = EditorStateStore()
    @ObservationIgnored private var pruneScheduled = false

    /// Forgets the history of documents that have closed. After the frame
    /// rather than at once: a tab being dragged is removed and inserted again
    /// in two steps, and its history must survive the gap between them.
    private func pruneEditorStates() {
        guard !pruneScheduled else { return }
        pruneScheduled = true
        FrameTasks.after { [weak self] in
            guard let self else { return }
            self.pruneScheduled = false
            self.editorStates.retain(Set(self.documents.map { AnyHashable($0.id) }))
        }
    }

    /// Bumped per edit while a comparison is up; see `scheduleDiffRefresh`.
    @ObservationIgnored var diffGeneration = 0

    /// The open folder, if any. See `EditorSession+Project`.
    var project: ProjectSession? {
        didSet {
            if oldValue?.tree.root != project?.tree.root { scheduleSettingsReload() }
            if oldValue !== project {
                project?.onRefresh = { [weak self] in self?.refreshDecorations() }
                refreshDecorations()
            }
        }
    }
    var showsSidebar = true
    var showsTabs = true {
        didSet { if !showsTabs { tabDrag = nil } }
    }
    /// Which view the sidebar shows. See `ActivityBar`.
    var sidebarView: SidebarView = .explorer
    /// The running `sidebarView` extensions, by key. See `ExtensionSidebar`.
    @ObservationIgnored var sidebarGuests: [String: SidebarGuest] = [:]
    /// The `sidebarSection` extensions' rows, by key. See `ExtensionSection`.
    @ObservationIgnored var sectionModels: [String: ExtensionSectionModel] = [:]
    /// The `fileDecorations` extensions' answers. See `ExtensionDecorations`.
    @ObservationIgnored let decorationProviders = DecorationProviders()
    var sidebarFraction: Float = 0.24

    /// HEAD's copy of each open document that has one, by document id. See
    /// `EditorSession+Git`.
    var gitBaselines: [Int: GitBaseline] = [:]
    let blame = BlameState()
    @ObservationIgnored var baselineHeads: [Int: GitHead] = [:]
    @ObservationIgnored var baselineRequests: [Int: Int] = [:]
    @ObservationIgnored var baselineDiffCache: (key: GitDiffKey, hunks: [DiffHunk])?
    @ObservationIgnored var baselineGeneration = 0
    @ObservationIgnored var marksCache: (key: MarksKey, marks: [EditorLineMark])?
    /// Fill changed lines as well as marking them in the gutter.
    var highlightsChangedLines: Bool {
        get { EditorToggle.highlightChangedLines.value(in: editorPreferences) }
        set { setEditorSetting(.highlightChangedLines, to: newValue) }
    }

    struct TabDrag {
        var documentID: Int
        var destination: Int
        var caretX: Float
    }
    var tabDrag: TabDrag?
    @ObservationIgnored var tabFrames: [Int: CanvasFrame] = [:]
    @ObservationIgnored var tabStripFrame = CanvasFrame(x: 0, y: 0, w: 0, h: 0)
    @ObservationIgnored var tabViewportFrame = CanvasFrame(x: 0, y: 0, w: 0, h: 0)
    @ObservationIgnored var tabPanTime: Double = 0
    /// The focused pane's tab strip scroll position.
    var tabScroll: ScrollPosition { focusedPane.tabScroll }

    /// Memo behind `activeLineCount`. Ignored by observation on purpose: it is
    /// derived from state that is already observed, and registering a write
    /// here would invalidate the view from inside the body that read it.
    @ObservationIgnored
    private var lineCountCache: (document: Int, bytes: Int, revision: Int, lines: Int)?

    /// Where this window's documents and folder are read and written: this
    /// machine's, or a host's for a remote folder (docs/lavaeditor-remote.md).
    /// Settings, caches and the session's own files are this machine's
    /// whatever this is, and do not go through it.
    let files: any WorkspaceFiles
    /// Where this window's folder is searched and its files listed — ripgrep,
    /// next to the files. See `files`.
    let workspaceSearch: any WorkspaceSearch
    /// Where this window's repositories are opened — libgit2, next to the
    /// objects. See `files`.
    let git: any WorkspaceGit
    /// Where this window's language servers run. See `files`.
    let processes: any WorkspaceProcesses
    /// Where the terminal panel's shells run. See `files`.
    let workspaceTerminals: any WorkspaceTerminals
    /// Where paired WASM extension models run. See `files`. Each is handed
    /// its extension's settings through `extensionSettingsRelay`.
    let workspaceExtensions: any WorkspaceExtensions
    let extensionSettingsRelay = ExtensionSettingsRelay()
    /// The host this window's folder is on; nil for this machine. A remote
    /// window leaves this machine's own records alone — its session, recent
    /// files and folders, the dock's jump list — which name local paths.
    let remoteHost: String?
    var isRemote: Bool { remoteHost != nil }

    enum RemoteStatus: Equatable {
        case connected
        case reconnecting
        case failed(String)
    }

    init(editor: Editor? = nil, seam: WorkspaceSeam = .local, workspaceName: String? = nil,
         detachedAgents: DetachedAgents? = DetachedAgents.local) {
        files = seam.files
        workspaceSearch = seam.search
        git = seam.git
        processes = seam.processes
        workspaceTerminals = seam.terminals
        workspaceExtensions = SettingsDeliveringExtensions(base: seam.extensions, relay: extensionSettingsRelay)
        remoteHost = seam.host
        self.detachedAgents = seam.host == nil ? detachedAgents : nil
        fontEditor = editor
        let levels = Self.windowZoomLevels
        let percent = AppSettings.int(forKey: "windowZoomPercent") ?? 100
        let scale = ContentScale(basePixelSize: FontStore.scale.basePixelSize, multipliers: levels,
                                 index: levels.firstIndex { Int(($0 * 100).rounded()) == percent })
        windowScale = scale
        if let editor { FontStore.apply(scale: scale, into: editor) }
        fonts = EditorFonts(editor: editor, scale: scale.multiplier)
        documents = [EditorDocument(id: takeID(), url: nil, text: "")]
        chromeFonts[scale.index] = fonts
        projectSearch.buffers = { [weak self] root in self?.searchBuffers(under: root) ?? [] }
        projectSearch.engine = workspaceSearch
        languageServers.processes = processes
        vimRegisters.clipboardRead = { ClipboardBridge.read() }
        vimRegisters.clipboardWrite = { ClipboardBridge.write($0) }
        languageServers.files = files
        languageServers.search = workspaceSearch
        startLanguageServers()
        recentProjectPaths = RecentProjects.load()
        startEditorSettings()
        profile = profiles.initial(workspace: workspaceName, rememberedName: AppSettings.string(forKey: "editorProfileName"))
        startExtensionWatcher()
    }

    func applyEditorPreferences(_ preferences: EditorPreferences) {
        let eldocChanged = eldocMode != preferences.eldocMode
        if editorPreferences != preferences { editorPreferences = preferences }
        if eldocChanged {
            if eldocMode { vimHoverMoved(to: controller.vimHoverOffset) }
            else { dismissHover() }
        }
        let font = DocumentFontPreferences(
            family: preferences.fontFamily, size: preferences.fontSize, lineHeight: preferences.lineHeight
        )
        guard fontPreferences != font else { return }
        fontPreferences = font
        reloadDocumentFaces()
    }

    private func reloadDocumentFaces() {
        let size = scaledFontSize(editorPreferences.fontSize)
        fontSettingsWarning = fonts.updateDocument(editorPreferences, size: size, editor: fontEditor)
        documentTabFonts.removeAll()
        zoomFonts.removeAll()
        resetDocumentZoom()
    }

    private func scaledFontSize(_ base: Float) -> Float {
        windowScale.multiplier == 1 ? base : max(1, (base * windowScale.multiplier).rounded())
    }

    enum WindowZoom { case increase, decrease, reset }

    func zoomWindow(_ command: WindowZoom) {
        var next = windowScale
        let changed = switch command {
        case .increase: next.zoomIn()
        case .decrease: next.zoomOut()
        case .reset: next.reset()
        }
        guard changed, let editor = fontEditor else { return }
        let localSize = documentZoomSize
        windowScale = next
        FontStore.apply(scale: next, into: editor)
        if let cached = chromeFonts[next.index] {
            fonts = cached
        } else {
            fonts = EditorFonts(editor: editor, scale: next.multiplier)
            chromeFonts[next.index] = fonts
        }
        reloadDocumentFaces()
        if let localSize { zoomDocument(to: localSize) }
        if terminal.font != nil {
            terminal.font = TerminalFont.load(into: editor, pixelSize: documentFont?.pixelSize ?? scaledFontSize(15))
        }
        AppSettings.set(Int((next.multiplier * 100).rounded()), forKey: "windowZoomPercent")
    }

    private struct DocumentFontPreferences: Equatable {
        let family: String
        let size: Float
        let lineHeight: Float
    }

    /// Restore before command-line files are opened, so an explicit file wins
    /// selection while reusing an existing tab from the previous session.
    func restoreSession() {
        if let path = AppSettings.value(forKey: "lastWorkspace", as: String.self), !path.isEmpty,
           FileManager.default.fileExists(atPath: path)
        {
            openWorkspace(URL(fileURLWithPath: path))
            if workspaceURL != nil { return }
        }
        if let path = AppSettings.value(forKey: "lastFolder", as: String.self), !path.isEmpty,
           files.isDirectory(URL(fileURLWithPath: path, isDirectory: true))
        {
            openFolder(URL(fileURLWithPath: path, isDirectory: true))
            if project != nil { return }
        }
        restoreImplicitSession()
    }

    /// The session kept in settings when no workspace or folder is open.
    /// Also migrates pre-per-folder snapshots that stored `projectRoot` here.
    func restoreImplicitSession() {
        guard let saved = AppSettings.value(forKey: "session", as: EditorSessionSnapshot.self) else {
            restoreAgentTabs()
            return
        }
        applySession(saved, revealActive: true)
        if !isRemote, let root = project?.tree.root.standardizedFileURL {
            AppSettings.set(root.path, forKey: "lastFolder")
            SessionPersistence.shared.adopt(sessionSnapshot(useLivePosition: false),
                                            at: .folder(root), markSaved: false)
        }
    }

    func applySession(_ saved: EditorSessionSnapshot, revealActive: Bool, agentLayout: AgentTabLayout? = nil) {
        backLocations.removeAll()
        forwardLocations.removeAll()
        detachProject()
        showsSidebar = saved.showsSidebar ?? true
        showsTabs = saved.showsTabs ?? true
        sidebarFraction = min(0.6, max(0.1, saved.sidebarFraction ?? 0.24))
        sidebarView = available(saved.sidebarView.flatMap(SidebarView.init(rawValue:)) ?? .explorer)
        if let fraction = saved.bottomPanelFraction {
            terminal.editorFraction = min(0.85, max(0.2, fraction))
        }

        var seen = Set<String>()
        let files = saved.files.filter { $0.path.hasPrefix("/") && seen.insert($0.path).inserted }
        cancelPendingClose()
        for terminal in agentTerminals { terminal.session.stop() }
        documents = EditorTabPolicy.restored(files.map {
            EditorDocument(id: takeID(), url: URL(fileURLWithPath: $0.path), text: "",
                           tabState: $0.tabState ?? .open,
                           position: $0.position?.editorPosition, isLoaded: false)
        })
        if documents.isEmpty {
            documents = [EditorDocument(id: takeID(), url: nil, text: "")]
        }
        activeIndex = documents.firstIndex { $0.url?.path == saved.activePath } ?? 0
        restorePanes(from: saved.paneLayout)
        tabScroll.scrollToTop()

        resetDocumentZoom()
        if let root = saved.projectRoot, root.hasPrefix("/") {
            restoreProject(root, expanded: Set(saved.expandedFolders ?? []))
        }
        reloadEditorSettings()
        if let size = saved.fontSize { zoomDocument(to: size) }
        controller.restore(active.position ?? .start)
        loadIfNeeded(activeIndex)
        if isSplit {
            for pane in panes where pane.id != focusedPaneID {
                if let index = documents.firstIndex(where: { $0.id == pane.activeID }) {
                    loadIfNeeded(index)
                    pane.controller.restore(documents[index].position ?? .start)
                }
            }
        }
        if revealActive {
            followActive()
        } else if let url = active.url, let project {
            project.selected = project.tree.path(of: url)
        }
        restoreAgentTabs(layout: agentLayout)
    }

    var sessionDestination: SessionPersistence.Destination {
        if let workspaceURL { return .workspace(workspaceURL) }
        if let root = project?.tree.root { return .folder(root.standardizedFileURL) }
        return .implicit
    }

    /// Called after the editor emits, including scroll-only redraws. Reading
    /// the controller here avoids polling or observed writes on every frame.
    func checkpointSession() {
        guard !isRemote else { return }
        let destination = sessionDestination
        if skipEmptyImplicitCheckpoint && destination == .implicit
            && !tracksAgentTabs && !documents.contains(where: { $0.url != nil })
        {
            return
        }
        if destination != .implicit || documents.contains(where: { $0.url != nil }) {
            skipEmptyImplicitCheckpoint = false
        }
        hasCheckpointed = true
        SessionPersistence.shared.checkpoint(sessionSnapshot(), to: destination, agents: agentTabLayout)
    }

    func sessionSnapshot(useLivePosition: Bool = true) -> EditorSessionSnapshot {
        let live = useLivePosition && active.isLoaded && !active.showsPicture ? controller.position() : nil
        let files = documents.compactMap { document -> EditorSessionSnapshot.File? in
            guard let url = document.url else { return nil }
            let position = (document.id == active.id ? live : nil) ?? document.position ?? .start
            return .init(path: url.standardizedFileURL.path, position: .init(position), tabState: document.tabState)
        }
        let hasProjectChrome = project != nil || workspaceURL != nil
        return .init(
            files: files, activePath: (active.url ?? documents.first { $0.id == active.preview?.sourceID }?.url)?.standardizedFileURL.path,
            fontSize: documentZoomSize,
            projectRoot: project?.tree.root.path,
            expandedFolders: project.map { $0.tree.expanded.subtracting([""]).sorted() },
            showsSidebar: hasProjectChrome ? showsSidebar : nil,
            sidebarFraction: hasProjectChrome ? sidebarFraction : nil,
            sidebarView: hasProjectChrome ? sidebarView.rawValue : nil,
            bottomPanelFraction: terminal.editorFraction == 0.66 ? nil : terminal.editorFraction,
            showsTabs: showsTabs ? nil : false,
            paneLayout: snapshotPaneLayout()
        )
    }

    func resetDocumentZoom() {
        zoomedDocument = nil
        documentZoomSize = nil
        zoomRemainder = 0
    }

    func zoom(by notches: Float) {
        guard notches.isFinite, documentFont != nil else { return }
        zoomRemainder += notches
        let steps = Int(min(40, max(-40, zoomRemainder.rounded(.towardZero))))
        guard steps != 0 else { return }
        zoomRemainder -= Float(steps)
        zoomDocument(to: (documentZoomSize ?? Int(editorPreferences.fontSize.rounded())) + steps)
    }

    private func zoomDocument(to requestedSize: Int) {
        guard let editor = fontEditor, let base = fonts.document ?? FontStore.default else { return }
        let baseSize = Int(editorPreferences.fontSize.rounded())
        let size = min(max(48, baseSize), max(min(8, baseSize), requestedSize))
        if size == baseSize {
            documentZoomSize = nil
            zoomedDocument = nil
            return
        }
        if documentZoomSize == size {
            zoomRemainder = 0
            return
        }
        if let cached = zoomFonts[size] {
            documentZoomSize = size
            zoomedDocument = cached
            return
        }
        let pixels = scaledFontSize(Float(size))
        guard let font = resizedDocumentFont(base, size: pixels, editor: editor) else {
            notice = "Could not load the editor font at \(size) px."
            return
        }
        let bold = fonts.documentBold.flatMap { resizedDocumentFont($0, size: pixels, editor: editor) }
        let italic = fonts.documentItalic.flatMap { resizedDocumentFont($0, size: pixels, editor: editor) }
        let boldItalic = fonts.documentBoldItalic.flatMap { resizedDocumentFont($0, size: pixels, editor: editor) }
        documentZoomSize = size
        zoomFonts[size] = (font, bold, italic, boldItalic)
        zoomedDocument = (font, bold, italic, boldItalic)
    }

    private func resizedDocumentFont(
        _ base: UIFont, size: Float, editor: Editor, tabColumns: Int? = nil
    ) -> UIFont? {
        guard let font = UIFont(path: base.path, pixelSize: size, faceIndex: base.faceIndex,
                                raster: base.raster, lineHeightMultiple: editorPreferences.lineHeight,
                                tabColumns: tabColumns),
              font.registerWithEngine(editor) else { return nil }
        font.useFallbacks(from: base, into: editor)
        return font
    }

    func takeID() -> Int {
        defer { nextID += 1 }
        return nextID
    }

    // MARK: - The document in front

    var active: EditorDocument {
        get { documents.indices.contains(activeIndex) ? documents[activeIndex] : documents[0] }
        set {
            guard documents.indices.contains(activeIndex) else { return }
            documents[activeIndex] = newValue
        }
    }

    /// The binding the editor writes through. The setter is the one place that
    /// knows an edit happened, so it is where `isModified` and `revision` are
    /// maintained.
    var text: Binding<String> {
        Binding(
            get: { [weak self] in self?.active.text ?? "" },
            set: { [weak self] in self?.activeTextEdited($0) }
        )
    }

    /// The text of document `id`, for a pane's editor. Only the focused
    /// pane's editor has the keyboard, so only the document in front is ever
    /// written through one of these; a write to another is taken as-is.
    func textBinding(for id: Int) -> Binding<String> {
        Binding(
            get: { [weak self] in self?.documents.first { $0.id == id }?.text ?? "" },
            set: { [weak self] newValue in
                guard let self else { return }
                if self.active.id == id { self.activeTextEdited(newValue); return }
                guard let index = self.documents.firstIndex(where: { $0.id == id }),
                      self.documents[index].text != newValue else { return }
                self.documents[index].text = newValue
                self.documents[index].isModified = true
                self.revision &+= 1
            }
        )
    }

    private func activeTextEdited(_ newValue: String) {
        guard documents.indices.contains(activeIndex) else { return }
        guard documents[activeIndex].saveUnavailable == nil else { return }
        guard documents[activeIndex].text != newValue else { return }
        // Bytes, not characters: `utf8.count` is stored, a character
        // count walks the buffer. One typed character is one to four.
        let grew = newValue.utf8.count - documents[activeIndex].text.utf8.count
        dismissBlameCard()
        documents[activeIndex].text = newValue
        markModified()
        if let diff = documents[activeIndex].diff, diff.isEditable,
           let sourceIdx = diffSourceIndex(for: diff), sourceIdx != activeIndex {
            documents[sourceIdx].text = newValue
            documents[sourceIdx].isModified = true
        }
        revision &+= 1
        // Matches found against the previous text point at characters
        // that have moved. Re-run rather than clear, so the bar keeps
        // working while the user types into the document.
        if find.isOpen, !find.query.isEmpty { runSearch() }
        if !insertingCompletion { textEdited(typedOne: (1...4).contains(grew)) }
    }

    /// Lines in the document in front, for the status bar.
    ///
    /// Counted off the UTF-8 bytes rather than by splitting the buffer, and
    /// then memoised: the status bar is rebuilt on every frame the window
    /// draws, and a scan of a 4 MB log is ~4 ms of it — spent to re-answer a
    /// number that can only have changed if the text did.
    ///
    /// Keyed on the byte count as well as `revision`, because a lazily-opened
    /// tab gets its text from `loadIfNeeded` rather than from the editing
    /// binding, and so arrives without a revision bump.
    var activeLineCount: Int {
        let doc = active
        let bytes = doc.text.utf8.count
        if let c = lineCountCache,
           c.document == doc.id, c.bytes == bytes, c.revision == revision
        {
            return c.lines
        }
        // The mounted editor has counted these already, for its gutter. Its
        // answer only counts if it is looking at *this* buffer: during a tab
        // switch it still holds the outgoing one for a frame.
        if let metrics = controller.metrics(forText: doc.text) {
            lineCountCache = (doc.id, bytes, revision, metrics.lines)
            return metrics.lines
        }
        // Otherwise count them here, over contiguous storage where there is
        // any: `reduce` on `String.UTF8View` goes through the view's iterator
        // a byte at a time, and on a buffer this size that is an order of
        // magnitude off a straight scan.
        let lines: Int
        if bytes == 0 {
            lines = 1
        } else {
            lines = doc.text.utf8.withContiguousStorageIfAvailable { buffer in
                var count = 1
                for byte in buffer where byte == 0x0A { count += 1 }
                return count
            } ?? doc.text.utf8.reduce(1) { $1 == 0x0A ? $0 + 1 : $0 }
        }
        lineCountCache = (doc.id, bytes, revision, lines)
        return lines
    }

    // MARK: - Switching

    private struct NavigationLocation {
        let id: Int
        let url: URL?
        let position: EditorPosition

        func matches(_ other: Self) -> Bool {
            (id == other.id || (url != nil && url == other.url))
                && position.anchor == other.position.anchor && position.focus == other.position.focus
        }
    }

    private var navigationLocation: NavigationLocation {
        let documentController = visibleDiff.flatMap { $0.isEditable ? $0.newController : nil } ?? controller
        let position = active.preview == nil && active.isLoaded && !active.showsPicture
            ? documentController.navigationPosition : nil
        return NavigationLocation(id: active.id, url: active.url,
                                  position: position ?? active.position ?? .start)
    }

    private func recordDeparture(_ origin: NavigationLocation) {
        guard !origin.matches(navigationLocation) else { return }
        appendDeparture(origin)
    }

    func recordCaretDeparture(_ position: EditorPosition, documentID: Int) {
        guard active.id == documentID else { return }
        appendDeparture(NavigationLocation(id: documentID, url: active.url, position: position))
    }

    private func appendDeparture(_ origin: NavigationLocation) {
        if !forwardLocations.isEmpty { forwardLocations.removeAll() }
        // A replaced empty scratch tab has neither a buffer nor a path to return to.
        guard origin.id == active.id || origin.url != nil || documents.contains(where: { $0.id == origin.id }) else { return }
        if backLocations.last?.matches(origin) == true { backLocations.removeLast() }
        backLocations.append(origin)
        if backLocations.count > 100 { backLocations.removeFirst() }
    }

    func navigateHistory(forward: Bool) {
        let origin = navigationLocation
        while let target = forward ? forwardLocations.popLast() : backLocations.popLast() {
            guard !target.matches(origin) else { continue }
            let index: Int
            if let open = documents.firstIndex(where: {
                $0.id == target.id || (target.url != nil && $0.url == target.url)
            }) {
                index = open
            } else {
                // Preview tabs may have been replaced. Reopen through the workspace's
                // file service so the same history works for remote workspaces.
                guard let url = target.url else { continue }
                var document = EditorDocument(id: takeID(), url: url, text: "", isLoaded: false)
                guard document.load(from: files) else { continue }
                documents.append(document)
                index = documents.count - 1
                refreshBaseline(index)
            }
            if forward { backLocations.append(origin) } else { forwardLocations.append(origin) }
            activate(index, recordHistory: false)
            documents[index].position = target.position
            controller.restore(target.position)
            if active.preview == nil {
                let destination = active.id
                FrameTasks.after { [weak self] in
                    guard let self, active.id == destination else { return }
                    controller.focus()
                }
            }
            return
        }
    }

    /// Brings `index` to the front, saving where the outgoing document was and
    /// restoring where the incoming one left off.
    func activate(_ index: Int, recordHistory: Bool = true) {
        guard documents.indices.contains(index), index != activeIndex else { return }
        let origin = navigationLocation
        defer { if recordHistory { recordDeparture(origin) } }
        stashPosition()
        activeIndex = index
        // Applied on the editor's next reconcile, which is the first moment
        // the new text is in it — see `EditorController.restore`.
        controller.restore(documents[index].position ?? .start)
        loadIfNeeded(index)
        // Offsets into the document being left mean nothing in this one.
        find.search = TextSearch()
        if find.isOpen, !find.query.isEmpty { runSearch() }
        followActive()
    }

    /// `:bn`, `:bp` and their menu items: the next tab of the focused pane.
    func cycleBuffers(forward: Bool) {
        let tabs = paneTabs.map(\.id)
        let count = tabs.count
        guard count > 1, let at = tabs.firstIndex(of: active.id) else { return }
        let next = tabs[(at + (forward ? 1 : count - 1)) % count]
        if let index = documents.firstIndex(where: { $0.id == next }) { activateBuffer(index) }
    }

    func activateBuffer(_ index: Int) {
        let leavingAgentTab = activeAgentTerminal.map { FocusManager.isFocused($0.session.focusID) } == true
            && index != activeIndex
        activate(index)
        if leavingAgentTab, active.preview == nil {
            let id = active.id
            FrameTasks.after { [weak self] in
                guard let self, active.id == id else { return }
                (visibleDiff?.newController ?? controller).focus()
            }
        }
    }

    /// Records the live editor position on the active document, before
    /// anything swaps the buffer out from under the editor.
    func stashPosition() {
        guard documents.indices.contains(activeIndex),
              documents[activeIndex].isLoaded,
              documents[activeIndex].preview == nil,
              !documents[activeIndex].showsPicture,
              let position = controller.requestedPosition
        else { return }
        documents[activeIndex].position = position
    }

    func toggleSVGSource() {
        guard active.isSVG, active.isLoaded else { return }
        if active.showsSVGSource {
            stashPosition()
            closeFind()
            documents[activeIndex].showsSVGSource = false
            if controller.isFocused { FocusManager.clear() }
        } else {
            let id = active.id
            documents[activeIndex].showsSVGSource = true
            controller.restore(active.position ?? .start)
            FrameTasks.after { [weak self] in
                guard let self, active.id == id, active.showsSVGSource else { return }
                controller.focus()
            }
        }
    }

    func loadIfNeeded(_ index: Int) {
        guard documents.indices.contains(index),
              !documents[index].isLoaded,
              documents[index].loadError == nil
        else { return }
        if !documents[index].load(from: files) {
            notice = "\(documents[index].name): \(documents[index].loadError ?? "could not be read")"
        } else if let url = documents[index].url {
            rememberFile(url)
            refreshBaseline(index)
        }
    }

    // MARK: - File actions

    func clearRecentFiles() {
        recentFiles = []
        AppSettings.set(recentFiles, forKey: "recentFiles")
    }

    private func rememberFile(_ url: URL) {
        guard !isRemote else { return }
        // Match open()'s identity so reopening a recent path finds its tab.
        let path = url.standardizedFileURL.path
        var updated: [String] = []
        AppSettings.update([String].self, forKey: "recentFiles") { stored in
            updated = Array(([path] + (stored ?? []).filter { $0 != path }).prefix(10))
            return updated
        }
        recentFiles = updated
    }

    func newDocument() {
        let origin = navigationLocation
        defer { recordDeparture(origin) }
        stashPosition()
        documents.append(EditorDocument(id: takeID(), url: nil, text: ""))
        activeIndex = documents.count - 1
        controller.restore(.start)
        notice = nil
    }

    func openFileDialog() {
        let urls = FileDialog.openFiles(title: "Open Files")
        open(urls)
    }

    /// Shared by the dialog, the menu, dropped files and the command line. A
    /// file already open is brought forward rather than opened twice — two
    /// tabs onto one file are two buffers, and the second save silently
    /// discards the first.
    func open(_ urls: [URL]) {
        open(urls, mode: .normal)
    }

    func open(_ urls: [URL], mode: EditorTabPolicy.OpenMode, onOpen: () -> Void = {}) {
        guard !urls.isEmpty else { return }
        let origin = navigationLocation
        notice = nil
        stashPosition()
        let outgoingID = active.id
        var target: Int?
        for url in urls {
            let resolved = url.standardizedFileURL
            switch EditorTabPolicy.opening(resolved, mode: mode, in: documents) {
            case .activate(let existing, let keepOpen):
                target = existing
                if keepOpen { keepTabOpen(existing) }
                if documents[existing].isLoaded {
                    rememberFile(resolved)
                } else {
                    // Retry a previously failed open: a recent file may have
                    // been restored or its permissions fixed since then.
                    documents[existing].loadError = nil
                }
            case .append(let state, let preview):
                if let preview { keepTabOpen(preview) }
                documents.append(EditorDocument(id: takeID(), url: resolved, text: "",
                                                tabState: state, isLoaded: false))
                target = documents.count - 1
            case .replacePreview(let preview):
                forgetTab(documents[preview].id)
                documents[preview] = EditorDocument(id: takeID(), url: resolved, text: "",
                                                    tabState: .preview, isLoaded: false)
                target = preview
            }
        }
        guard let target else { return }
        // Straight to the index rather than through `activate`, which stashes
        // the outgoing position — already done above, and doing it twice would
        // record the *incoming* document's zero.
        activeIndex = target
        controller.restore(documents[target].position ?? .start)
        loadIfNeeded(target)
        if active.id != outgoingID {
            dismissHover()
            completion = nil
            find.search = TextSearch()
            if find.isOpen, !find.query.isEmpty { runSearch() }
        }
        // Replaces a single untouched scratch document. Opening a file into a
        // window that has never been typed in should not leave an empty tab
        // behind, and every editor does this.
        if documents.count > 1,
           let scratch = documents.firstIndex(where: {
               $0.preview == nil && $0.url == nil && $0.tabState == .open && !$0.isModified && $0.text.isEmpty
           }),
           !documents.contains(where: { $0.preview?.sourceID == documents[scratch].id }),
           scratch != activeIndex
        {
            forgetTab(documents[scratch].id)
            documents.remove(at: scratch)
            if scratch < activeIndex { activeIndex -= 1 }
        }
        followActive()
        onOpen()
        recordDeparture(origin)
    }

    @discardableResult
    func save() -> Bool { saveDocument(activeIndex) }

    @discardableResult
    func saveAs() -> Bool { saveDocument(activeIndex, choosePath: true) }

    @discardableResult
    func saveAllBuffers() -> Bool {
        for index in documents.indices where documents[index].isModified {
            guard saveDocument(index) else { return false }
        }
        return true
    }

    /// Save All can write a background tab without changing the mounted buffer
    /// or recording its caret on a different document.
    /// `overwrite` writes even over a file another program changed since the
    /// buffer last matched it — the answer to the question that asks.
    func saveDocument(_ index: Int, choosePath: Bool = false, overwrite: Bool = false) -> Bool {
        guard documents.indices.contains(index) else { return false }
        let document = documents[index]
        if let error = document.saveUnavailable {
            notice = "Could not save \(document.name): \(error)"
            return false
        }
        if let diff = document.diff {
            if let sourceIdx = diffSourceIndex(for: diff) {
                documents[sourceIdx].text = documents[index].text
                guard saveDocument(sourceIdx, choosePath: choosePath) else { return false }
                documents[index].isModified = false
                keepTabOpen(index)
                return true
            }
            guard let target = diff.url else { return false }
            do {
                try files.write(Data(documents[index].text.utf8), to: target)
                documents[index].isModified = false
                keepTabOpen(index)
                rememberFile(target)
                project?.refreshStatus()
                notice = nil
                return true
            } catch {
                notice = "Could not save \(target.lastPathComponent): \(error.localizedDescription)"
                return false
            }
        }
        let gone = document.isDeletedOnDisk
            || (!choosePath && document.url != nil && documents[index].diskChange(files: files) == .gone)
        let treatAsNew = choosePath || gone
        let target: URL
        if let url = document.url, !treatAsNew {
            target = url
        } else {
            if index != activeIndex { activate(index) }
            guard let url = FileDialog.saveFile(title: "Save As", defaultName: document.name,
                                                directory: saveDirectory(for: document)) else { return false }
            target = url
        }
        if !overwrite, !treatAsNew, refuseOverwritingChangedFile(index) { return false }
        if let error = documents[index].save(to: target, files: files) {
            notice = "Could not save \(target.lastPathComponent): \(error)"
            return false
        }
        pendingDeleted.removeAll { $0 == documents[index].id }
        keepTabOpen(index)
        if let url = documents[index].url { rememberFile(url) }
        // The file may have just become tracked, or the user committed from
        // a terminal while it was open; saving is a cheap moment to ask.
        refreshBaseline(index)
        if !choosePath, document.url != nil { project?.refreshStatus() }
        notice = "Saved \(documents[index].name)"
        return true
    }

    /// Where Save As opens: beside the file if it has been saved before,
    /// else in the open folder, else beside the workspace file — never the
    /// home folder while the window has a place of its own.
    func saveDirectory(for document: EditorDocument) -> URL? {
        if let dir = document.url?.deletingLastPathComponent(), files.isDirectory(dir) {
            return dir
        }
        return project?.tree.root
            ?? workspaceURL?.deletingLastPathComponent()
    }

    func reload() {
        guard documents.indices.contains(activeIndex),
              documents[activeIndex].url != nil else { return }
        if documents[activeIndex].load(from: files) {
            controller.restore(documents[activeIndex].position ?? .start)
            refreshBaseline(activeIndex)
            notice = "Reloaded \(documents[activeIndex].name)"
        } else {
            notice = "Could not reload: \(documents[activeIndex].loadError ?? "unknown error")"
        }
    }

    /// Whether File → Revert File can run: a file that has a copy on disk
    /// and a buffer that may be written.
    /// Re-reads an open, unmodified document if its bytes on disk differ from
    /// what the tab holds (for example, after an agent or external editor wrote
    /// it). A tab with unsaved edits is left alone.
    @discardableResult
    func reloadIfChangedOnDisk(_ index: Int) -> Bool {
        guard documents.indices.contains(index) else { return false }
        let document = documents[index]
        if let diff = document.diff, diff.isEditable, !document.isModified, let url = diff.url,
           let data = try? files.read(url), data != Data(document.text.utf8),
           let fresh = String(data: data, encoding: .utf8) {
            documents[index].text = fresh
            diff.update(new: fresh)
            return true
        }
        if let url = document.url, document.isRasterImage,
           document.isLoaded || document.loadError != nil {
            let info = files.info(url, followingLinks: true)
            guard info != document.rasterInfo else { return false }
            documents[index].loadRaster(info: info)
            return true
        }
        guard let url = document.url, document.isLoaded, !document.isModified, document.preview == nil,
              let data = try? files.read(url), data != Data(document.text.utf8) else { return false }
        if index == activeIndex { stashPosition() }
        guard documents[index].load(from: files) else { return false }
        if index == activeIndex && visibleDiff == nil {
            controller.restore(documents[index].position ?? .start)
        }
        refreshBaseline(index)
        return true
    }

    /// Re-reads every open, unmodified document (optionally restricted to
    /// specific parent directories) whose bytes on disk are not what the tab
    /// shows.
    func rereadChangedDocuments(inFolders folders: Set<String>? = nil) {
        for index in documents.indices {
            if let folders {
                let fileURL = documents[index].diff?.url ?? documents[index].url
                guard let dir = fileURL?.standardizedFileURL.deletingLastPathComponent().path,
                      folders.contains(dir) else { continue }
            }
            reloadIfChangedOnDisk(index)
        }
    }

    var canRevert: Bool {
        documents.indices.contains(activeIndex)
            && active.url != nil
            && !active.isDeletedOnDisk
            && active.saveUnavailable == nil
    }

    /// Puts the file as it is on disk back into the buffer, as one edit.
    ///
    /// Unlike Reload from Disk, which reads the file in place of the buffer
    /// and leaves nothing to undo, this is an edit like any other — Ctrl+Z
    /// brings the discarded changes back. That is why it asks nothing first.
    /// Only the part that differs is replaced, so the caret and the scroll
    /// stay where they were.
    func revertFile() {
        guard canRevert, let url = active.url else { return }
        let data: Data
        do {
            data = try files.read(url)
        } catch {
            notice = "Could not revert: \(error.localizedDescription)"
            return
        }
        guard let disk = String(data: data, encoding: .utf8) else {
            notice = "Could not revert: \(url.lastPathComponent) is not valid UTF-8 on disk."
            return
        }
        let name = active.name
        if !replaceWholeText(with: disk) {
            guard active.text == disk else {
                notice = "Could not revert \(name): the editor is not showing it."
                return
            }
        }
        documents[activeIndex].adoptDisk(data, files: files)
        documents[activeIndex].isModified = false
        refreshBaseline(activeIndex)
        notice = "Reverted \(name) — Ctrl+Z brings the changes back"
    }

    /// Makes the document in front read `new`, through the editor as one
    /// undo step, replacing only the span that differs. False when nothing
    /// was applied — the editor is not mounted, or the text is already `new`.
    /// `editor` is the one showing the document: the main editor, or a
    /// comparison's new side while the document is in a diff.
    @discardableResult
    func replaceWholeText(with new: String, through editor: EditorController? = nil) -> Bool {
        // `insert`, not `replace`: `replace` is for search matches and skips
        // an empty range, which is what putting back text that was only
        // deleted comes to — Revert File refused exactly that edit.
        guard let splice = TextSplice.between(active.text, new),
              (editor ?? controller).insert(splice.replacement, replacing: splice.range) else { return false }
        revision &+= 1
        markModified()
        if find.isOpen { runSearch() }
        return true
    }

    // MARK: - Closing

    /// Asks first when there is something to lose. The question is the whole
    /// reason closing is not one line: a text editor that drops unsaved work
    /// on Ctrl+W is a text editor nobody uses twice.
    func requestClose(_ index: Int? = nil) {
        let target = index ?? activeIndex
        guard pendingClose == nil, documents.indices.contains(target) else { return }
        // If a diff tab mirrors an open normal tab, the normal tab still holds
        // the unsaved edits, so closing the diff tab loses nothing.
        let ownsUnsaved: Bool
        if let diff = documents[target].diff, diffSourceIndex(for: diff) != nil {
            ownsUnsaved = false
        } else {
            ownsUnsaved = documents[target].isModified
        }
        // Another pane still has it open: closing this tab loses nothing.
        let shownElsewhere = isSplit && panes.contains {
            $0.id != focusedPaneID && $0.tabIDs.contains(documents[target].id)
        }
        if ownsUnsaved, !shownElsewhere {
            if target != activeIndex { activate(target) }
            pendingClose = documents[target].id
            return
        }
        close(target)
    }

    func close(_ index: Int) {
        guard documents.indices.contains(index) else { return }
        let sourceID = documents[index].id
        for preview in documents.filter({ $0.preview?.sourceID == sourceID }) {
            if let tab = documents.firstIndex(where: { $0.id == preview.id }) { close(tab) }
        }
        guard let index = documents.firstIndex(where: { $0.id == sourceID }) else { return }
        // Close the viewer's PTY. The agent's pane stays in tmux.
        if case .terminal(let terminal)? = documents[index].preview?.content {
            terminal.session.stop()
        }
        let origin = index == activeIndex ? navigationLocation : nil
        defer { if let origin { recordDeparture(origin) } }
        if pendingClose == documents[index].id { pendingClose = nil }
        if saveConflict == documents[index].id { saveConflict = nil }
        pendingDeleted.removeAll { $0 == documents[index].id }
        // Split: another pane may still show it, and then only this tab goes.
        if closeTabInPane(documents[index].id) { return }
        forgetTab(documents[index].id)
        // Clamp against the shorter strip during the closing layout, so
        // the new tab row and its scroll offset reach the renderer together.
        tabScroll.scroll(to: tabScroll.offset)
        if documents.count == 1 {
            documents = [EditorDocument(id: takeID(), url: nil, text: "")]
            activeIndex = 0
            controller.restore(.start)
            return
        }
        let closingActive = index == activeIndex
        let activeID = active.id
        // The neighbour in this pane's strip, which is the document list's
        // order until the window is split.
        let neighbour = closingActive ? closedTabNeighbour(of: documents[index].id) : nil
        documents.remove(at: index)
        if closingActive {
            activeIndex = neighbour.flatMap { id in documents.firstIndex { $0.id == id } }
                ?? min(index, documents.count - 1)
            controller.restore(documents[activeIndex].position ?? .start)
            loadIfNeeded(activeIndex)
        } else if let i = documents.firstIndex(where: { $0.id == activeID }) {
            activeIndex = i
        }
    }

    /// Drops `id` at `dest` and keeps `activeIndex` on the same document.
    func reorderTab(id: Int, to dest: Int) {
        // In the focused pane's strip; the document list follows while there
        // is one pane, as it is what a saved session's tab order is read from.
        let tabs = paneTabs
        guard let from = tabs.firstIndex(where: { $0.id == id }) else {
            return
        }
        let isPinned = tabs[from].tabState == .pinned
        let destination = EditorTabPolicy.dragDestination(
            dest, in: tabs.filter { $0.id != id }, isPinned: isPinned
        )
        guard from != destination else { return }
        let pane = focusedPane
        var order = tabs.map(\.id)
        order.remove(at: from)
        order.insert(id, at: destination)
        pane.tabIDs = order
        guard !isSplit else { return }
        let activeID = active.id
        let byID = Dictionary(documents.map { ($0.id, $0) }, uniquingKeysWith: { a, _ in a })
        documents = order.compactMap { byID[$0] }
        if let index = documents.firstIndex(where: { $0.id == activeID }) {
            activeIndex = index
        }
    }

    func dragTab(_ id: Int, _ value: DragGestureValue) {
        if value.phase == .ended {
            defer { tabDrag = nil }
            guard let drag = tabDrag, drag.documentID == id,
                  value.y >= tabStripFrame.y, value.y <= tabStripFrame.y + tabStripFrame.h else { return }
            reorderTab(id: id, to: drag.destination)
            return
        }
        // A renderer-side scroll moves tabs without a layout pass. Refresh
        // their frames before the next drag event resolves a destination.
        ViewInvalidation.markNeedsLayout()
        updateTabDrag(id, x: value.x)
    }

    func advanceTabDrag() {
        guard let drag = tabDrag else { return }
        let now = FrameScheduler.now()
        let dt = min(0.05, max(0, now - tabPanTime))
        tabPanTime = now
        let pointer = PointerState.window
        guard pointer.y >= tabViewportFrame.y,
              pointer.y <= tabViewportFrame.y + tabViewportFrame.h else { return }
        let direction: Float = pointer.x < tabViewportFrame.x + 24 ? -1
            : (pointer.x > tabViewportFrame.x + tabViewportFrame.w - 24 ? 1 : 0)
        if direction != 0 {
            tabScroll.scroll(to: tabScroll.offset + direction * 480 * Float(dt))
        }
        updateTabDrag(drag.documentID, x: pointer.x)
    }

    private func updateTabDrag(_ id: Int, x: Float) {
        let isPinned = documents.first(where: { $0.id == id })?.tabState == .pinned
        let remaining = paneTabs.filter { $0.id != id }
        let proposed = remaining.firstIndex { document in
            guard let frame = tabFrames[document.id] else { return false }
            return x < frame.x + frame.w * 0.5
        } ?? remaining.count
        let destination = EditorTabPolicy.dragDestination(proposed, in: remaining, isPinned: isPinned)
        let caretX: Float
        if destination < remaining.count, let frame = tabFrames[remaining[destination].id] {
            caretX = frame.x - 2
        } else if let last = remaining.last, let frame = tabFrames[last.id] {
            caretX = frame.x + frame.w + 2
        } else {
            caretX = tabStripFrame.x + 4
        }
        if tabDrag?.documentID != id || tabDrag?.destination != destination || tabDrag?.caretX != caretX {
            tabDrag = TabDrag(documentID: id, destination: destination, caretX: caretX)
        }
    }

    /// Resolves the pending question. `save` writes first and keeps the
    /// document open if the write fails — losing the file to a failed save is
    /// the same loss the question exists to prevent.
    func resolvePendingClose(save shouldSave: Bool) {
        guard let id = pendingClose,
              let index = documents.firstIndex(where: { $0.id == id }) else {
            cancelPendingClose()
            return
        }
        if shouldSave, !saveDocument(index) {
            cancelPendingClose()
            return
        }
        close(index)
        continueClosingTabs()
    }

    var closingDocument: EditorDocument? {
        documents.first { $0.id == pendingClose }
    }

    func cancelPendingClose() {
        pendingClose = nil
        closeQueue.removeAll()
        retainedBufferAfterClose = nil
    }

    func requestCloseTabs(_ action: EditorTabPolicy.BulkClose, from index: Int, includingPinned: Bool = false) {
        guard pendingClose == nil else { return }
        var ids = EditorTabPolicy.closing(action, from: index, in: documents, includingPinned: includingPinned)
        if case .others = action, documents.indices.contains(index) {
            let keep = documents[index]
            // A preview needs its source tab. Closing the source also closes the preview.
            ids.removeAll { $0 == keep.preview?.sourceID }
            retainedBufferAfterClose = keep.id
        }
        closeQueue = ids.map { ($0, includingPinned) }
        continueClosingTabs()
    }

    private func continueClosingTabs() {
        while pendingClose == nil, !closeQueue.isEmpty {
            let target = closeQueue.removeFirst()
            if let index = documents.firstIndex(where: {
                $0.id == target.id && (target.includingPinned || $0.tabState != .pinned)
            }) {
                requestClose(index)
            }
        }
        if pendingClose == nil, let id = retainedBufferAfterClose {
            retainedBufferAfterClose = nil
            if let index = documents.firstIndex(where: { $0.id == id }) { activateBuffer(index) }
        }
    }

    func keepTabOpen(_ index: Int) {
        let state = documents[index].tabState
        if state == .preview { documents[index].tabState = state.keptOpen }
    }

    func toggleTabPin(_ index: Int) {
        let activeID = active.id
        let pinning = documents[index].tabState != .pinned
        EditorTabPolicy.togglePin(at: index, in: &documents)
        if let index = documents.firstIndex(where: { $0.id == activeID }) { activeIndex = index }
        if pinning { tabScroll.scrollToTop() }
    }

    func forgetTab(_ id: Int) {
        if !vimMarks.isEmpty, let document = documents.first(where: { $0.id == id }) {
            archiveVimMarks(in: document)
        }
        backLocations.removeAll { $0.id == id && $0.url == nil }
        forwardLocations.removeAll { $0.id == id && $0.url == nil }
        baselineHeads[id] = nil
        baselineRequests[id] = nil
        gitBaselines[id] = nil
        tabFrames[id] = nil
    }

    // MARK: - Find and replace

    func openFind(replace: Bool) {
        FocusManager.clear()
        find.isOpen = true
        find.showsReplace = replace
        findQueryFocused = true
        if !find.query.isEmpty { runSearch() }
    }

    func closeFind() {
        find.isOpen = false
        findQueryFocused = false
        find.search = TextSearch()
        controller.focus()
    }

    /// Recomputes highlights near the caret. Document edits also call this,
    /// so only explicit navigation can change the editor's selection.
    func runSearch() {
        find.hasRevealedMatch = false
        guard !find.query.isEmpty else {
            find.search = TextSearch()
            return
        }
        let caret = controller.position()?.focus ?? 0
        find.search.find(
            find.query, in: active.text,
            caseSensitive: find.caseSensitive, near: caret
        )
        find.searchedRevision = revision
    }

    func findNext() {
        if !find.search.isActive || find.searchedRevision != revision { runSearch() }
        if find.hasRevealedMatch { find.search.next() }
        revealCurrentMatch()
    }

    func findPrevious() {
        if !find.search.isActive || find.searchedRevision != revision { runSearch() }
        find.search.previous()
        revealCurrentMatch()
    }

    private func revealCurrentMatch() {
        guard let match = find.search.current else { return }
        let origin = navigationLocation
        find.hasRevealedMatch = controller.reveal(range: match)
        if find.hasRevealedMatch { recordDeparture(origin) }
    }

    func replaceCurrent() {
        guard find.search.current != nil else { return }
        // Against the buffer as it is now. Offsets from before an edit point
        // at characters that have moved, and replacing there corrupts text the
        // user never selected.
        if find.searchedRevision != revision { runSearch() }
        guard controller.replaceCurrent(find.search, with: find.replacement) else { return }
        revision &+= 1
        markModified()
        runSearch()
    }

    func replaceAll() {
        if find.searchedRevision != revision { runSearch() }
        let count = controller.replaceAll(find.search, with: find.replacement)
        guard count > 0 else {
            notice = "No matches to replace"
            return
        }
        revision &+= 1
        markModified()
        notice = "Replaced \(count) \(count == 1 ? "match" : "matches")"
        runSearch()
    }

    /// The editor wrote through its own binding, which set this already for a
    /// keystroke — but a replace goes through the controller, and the binding
    /// setter that would have noticed runs before `isModified` means anything.
    private func markModified() {
        guard documents.indices.contains(activeIndex) else { return }
        keepTabOpen(activeIndex)
        documents[activeIndex].isModified = true
    }

    /// The Extensions menu's rows for the tab in front: selection edits and
    /// commands for its language, and commands for any tab.
    var matchingExtensionCommands: [InstalledCommand] {
        extensions.commands.filter { installed in
            let command = installed.command
            guard command.isMenuCommand else { return false }
            if active.preview != nil || active.showsPicture || !active.isLoaded {
                return command.appliesWithoutDocument
            }
            return command.matches(language: active.language.rawValue, url: active.url)
        }
    }

    /// Runs an Extensions-menu row, whichever kind it is.
    func runExtension(_ installed: InstalledCommand) {
        switch installed.command.kind {
        case .selectionEdit: formatSelection(using: installed)
        case .command: runExtensionCommand(installed)
        default: break
        }
    }

    /// A general extension command: hands it the tab in front, then does
    /// what it asked for — its edits as one undo step if the document has
    /// not changed meanwhile, the files it opened, its message.
    func runExtensionCommand(_ installed: InstalledCommand) {
        guard !extensionRunning else { return }
        let hasDocument = active.preview == nil && active.isLoaded && !active.showsPicture
            && active.text.utf8.count <= SelectionExtension.limit
        guard hasDocument || installed.command.appliesWithoutDocument else { return }
        let position = hasDocument ? controller.position() : nil
        let anchor = position?.anchor ?? 0, focus = position?.focus ?? 0
        let context = CommandExtension.Context(
            documentID: active.id, revision: revision, path: active.url?.path ?? "",
            language: active.language.rawValue, projectRoot: project?.tree.root.path ?? "",
            text: hasDocument ? active.text : nil,
            selection: min(anchor, focus)..<max(anchor, focus), caret: focus
        )
        let base = project?.tree.root ?? active.url?.deletingLastPathComponent()
        let owner = LanguageSessionRef(self)
        extensionRunning = true
        notice = "Running \(installed.command.title)…"
        let models = modelCommands, root = extensionWorkspaceRoot
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result {
                guard let models else { throw SelectionExtension.Failure(message: "The extension host is not running.") }
                return try models.command(installed, context: context, root: root)
            }
            MainQueue.async {
                guard let session = owner.session else { return }
                session.extensionRunning = false
                session.notice = nil
                switch result {
                case .failure(let error):
                    session.notice = "\(installed.command.title): \(error.localizedDescription)"
                case .success(let outcome):
                    session.apply(outcome, of: installed, base: base)
                }
            }
        }
    }

    private func apply(_ outcome: CommandExtension.Outcome, of installed: InstalledCommand, base: URL?) {
        if let edited = outcome.edited {
            guard active.id == edited.documentID, revision == edited.revision, active.saveUnavailable == nil else {
                notice = "\(installed.command.title): the document changed while it ran. Its edits were discarded."
                return
            }
            replaceWholeText(with: edited.text)
        }
        func resolve(_ path: String) -> URL {
            (path.hasPrefix("/") ? URL(fileURLWithPath: path)
                : (base ?? URL(fileURLWithPath: FileManager.default.currentDirectoryPath)).appendingPathComponent(path))
                .standardizedFileURL
        }
        for (path, diagnostics) in outcome.diagnostics {
            let file = resolve(path).path
            problems.publish(Self.problems(diagnostics, path: file, source: installed.command.title),
                             path: file, by: "\(installed.extensionID)/\(installed.command.id)")
        }
        for (path, line) in outcome.opens {
            let url = resolve(path)
            open([url.standardizedFileURL], mode: .normal) {
                if line > 0, active.isLoaded, active.url?.standardizedFileURL == url.standardizedFileURL {
                    moveCaret(toLine: line)
                }
            }
        }
        if let message = outcome.message, !message.isEmpty { notice = message }
    }

    /// Puts the caret at `line` and `column` of the tab in front, both
    /// one-based; a column past the line's end stops at it.
    func moveCaret(toLine line: Int, column: Int = 1) {
        // In characters: the controller takes offsets, and still holds the
        // previous tab's buffer this frame.
        var offset = 0, newlines = 0
        var text = active.text[...]
        while newlines < line - 1, let character = text.first {
            if character.isNewline { newlines += 1 }
            offset += 1
            text = text.dropFirst()
        }
        var columns = 1
        while columns < column, let character = text.first, !character.isNewline {
            columns += 1
            offset += 1
            text = text.dropFirst()
        }
        select(offset..<offset)
    }

    func formatSelection(using installed: InstalledCommand) {
        guard installed.command.matches(language: active.language.rawValue, url: active.url) else { return }
        guard !extensionRunning, active.saveUnavailable == nil else { return }
        guard let position = controller.position(), position.anchor != position.focus else {
            notice = "Select text to format first"
            return
        }
        let range = min(position.anchor, position.focus)..<max(position.anchor, position.focus)
        let text = active.text
        guard range.lowerBound >= 0,
              let end = text.index(text.startIndex, offsetBy: range.upperBound, limitedBy: text.endIndex)
        else { return }
        let start = text.index(text.startIndex, offsetBy: range.lowerBound)
        guard text.utf8.distance(from: start, to: end) <= SelectionExtension.limit else {
            notice = "Selection exceeds 8 MiB."
            return
        }
        let selection = String(text[start..<end])
        let documentID = active.id
        let originalRevision = revision
        let startByte = text.utf8.distance(from: text.startIndex, to: start)
        let owner = LanguageSessionRef(self)
        extensionRunning = true
        notice = "Running \(installed.command.title)…"
        let models = modelCommands, root = extensionWorkspaceRoot
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result {
                guard let models else { throw SelectionExtension.Failure(message: "The extension host is not running.") }
                return try models.selectionEdit(installed, text: selection, document: documentID,
                                                revision: originalRevision, startByte: startByte, root: root)
            }
            MainQueue.async {
                guard let session = owner.session else { return }
                session.extensionRunning = false
                switch result {
                case .failure(let error):
                    session.notice = "\(installed.command.title): \(error.localizedDescription)"
                case .success(let replacement):
                    session.notice = nil
                    guard session.active.id == documentID, session.revision == originalRevision,
                          session.active.saveUnavailable == nil,
                          session.active.text.utf8.elementsEqual(text.utf8),
                          let current = session.controller.position(),
                          current.anchor == position.anchor, current.focus == position.focus else {
                        session.notice = "Selection changed. Extension edit discarded."
                        return
                    }
                    guard !selection.utf8.elementsEqual(replacement.utf8),
                          session.controller.replace([range], with: replacement) == 1 else { return }
                    session.revision &+= 1
                    session.markModified()
                    if session.find.isOpen { session.runSearch() }
                }
            }
        }
    }

    // MARK: - Go to line

    func openGoto() {
        FocusManager.clear()
        gotoOpen = true
        gotoLine = ""
        gotoFocused = true
    }

    func closeGoto() {
        gotoOpen = false
        gotoFocused = false
        controller.focus()
    }

    func performGoto() {
        defer { closeGoto() }
        guard let line = Int(gotoLine.trimmingCharacters(in: .whitespaces)), line > 0 else {
            notice = "Not a line number: \(gotoLine)"
            return
        }
        let origin = navigationLocation
        controller.reveal(line: line)
        recordDeparture(origin)
    }

    // MARK: - Command line

    /// Returns false when the command line already names a workspace file or
    /// project folder, so startup goes straight to that target's saved state
    /// instead of loading and tearing down the previous session first.
    func shouldRestorePreviousSession(forArguments arguments: [String], relativeTo directory: URL) -> Bool {
        var remaining = arguments
        if let flag = remaining.firstIndex(of: "--diff"), remaining.count > flag + 2 {
            remaining.removeSubrange(flag...(flag + 2))
        }
        let urls = remaining
            .filter { !$0.hasPrefix("-") }
            .map { URL(fileURLWithPath: $0, relativeTo: directory).standardizedFileURL }
        let hasWorkspace = urls.contains {
            $0.pathExtension.lowercased() == EditorWorkspace.pathExtension && !files.isDirectory($0)
        }
        let hasFolder = urls.contains { $0.hasDirectoryPath || files.isDirectory($0) }
        return !hasWorkspace && !hasFolder
    }

    func openArguments(_ arguments: [String], relativeTo directory: URL) {
        func fileURL(_ path: String) -> URL {
            URL(fileURLWithPath: path, relativeTo: directory).standardizedFileURL
        }

        // `--diff old new`: the new file opens as a document and the old one
        // is only read, as the left column.
        if let flag = arguments.firstIndex(of: "--diff"), arguments.count > flag + 2 {
            let old = fileURL(arguments[flag + 1])
            let new = fileURL(arguments[flag + 2])
            var rest = arguments
            rest.removeSubrange(flag...(flag + 2))
            openArguments(rest, relativeTo: directory)
            compare(old, with: new)
            return
        }
        var urls = arguments
            .filter { !$0.hasPrefix("-") }
            .map(fileURL)
        if let workspace = urls.first(where: {
            $0.pathExtension.lowercased() == EditorWorkspace.pathExtension && !files.isDirectory($0)
        }) {
            openWorkspace(workspace)
            return
        }
        // A folder on the command line is the project, as `code .` makes it.
        if let folder = urls.first(where: { $0.hasDirectoryPath || files.isDirectory($0) }) {
            openFolder(folder)
            urls.removeAll { $0.hasDirectoryPath || files.isDirectory($0) }
        }
        open(urls)
    }

    /// True when anything anywhere is unsaved — what the window asks before
    /// letting itself be closed.
    var hasUnsavedWork: Bool { documents.contains { $0.isModified } }

    /// Open documents with unsaved edits, deduplicated against diff tabs that
    /// mirror an open normal tab.
    var modifiedDocuments: [EditorDocument] {
        documents.filter { document in
            guard document.isModified else { return false }
            if let diff = document.diff, diffSourceIndex(for: diff) != nil { return false }
            return true
        }
    }

    /// Requests closing or reloading the window. Opens the unsaved-changes
    /// modal and returns `false` if any buffer has unsaved edits; otherwise
    /// performs the action via `onConfirmExit` and returns `true`.
    @discardableResult
    func requestExit(_ action: PendingExit) -> Bool {
        if hasUnsavedWork {
            pendingExit = action
            return false
        }
        pendingExit = nil
        onConfirmExit?(action)
        return true
    }

    func cancelPendingExit() {
        pendingExit = nil
    }

    /// Resolves `pendingExit`: `save: true` runs Save All first and proceeds
    /// only if every modified buffer saves; `save: false` discards unsaved
    /// edits and continues immediately.
    func resolvePendingExit(save: Bool) {
        guard let action = pendingExit else { return }
        pendingExit = nil
        if save {
            guard saveAllBuffers() else { return }
        }
        onConfirmExit?(action)
    }

    // MARK: - Path actions (status-bar context menu)

    /// Puts the active file's filesystem path on the clipboard.
    func copyActivePath() {
        guard let url = active.url else { return }
        ClipboardBridge.write(url.path)
    }

    /// Opens the active file's folder in the desktop file manager.
    ///
    /// The folder, not the file: `FileManager1.ShowItems` would highlight it,
    /// but that is a blocking D-Bus round trip, and a missing owner looks
    /// like a hang on the frame that opened the menu. `xdg-open` of the
    /// directory is what still works when no file manager is listening.
    func revealActiveInFileManager() {
        guard let url = active.url else { return }
        let folder = url.standardizedFileURL.deletingLastPathComponent()
        guard FileManager.default.fileExists(atPath: folder.path) else {
            notice = "Folder no longer exists"
            return
        }
        if !FileLocation.open(folder) {
            notice = "Could not open file location"
        }
    }

    /// A folder of this machine in the desktop's file manager.
    func openInFileManager(_ folder: URL) {
        if !FileLocation.open(folder) { notice = "Could not open \(folder.path)" }
    }

    /// Opens a link clicked in a Markdown preview: web/mailto URLs go to the
    /// desktop browser via `xdg-open`; relative or absolute file paths open in
    /// the editor resolved against the active document's directory.
    func openMarkdownLink(_ target: String) {
        let trimmed = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return }

        if trimmed.hasPrefix("http://") || trimmed.hasPrefix("https://") || trimmed.hasPrefix("mailto:") {
            if !FileLocation.openTarget(trimmed) {
                notice = "Could not open \(trimmed)"
            }
            return
        }

        // Ignore in-document anchor-only links (`#section`) for now.
        if trimmed.hasPrefix("#") { return }

        // Strip any `#anchor` suffix before resolving the filesystem path.
        let pathPart = trimmed.split(separator: "#", maxSplits: 1).first.map(String.init) ?? trimmed
        let decoded = pathPart.removingPercentEncoding ?? pathPart
        let resolved: URL
        if decoded.hasPrefix("/") {
            resolved = URL(fileURLWithPath: decoded).standardizedFileURL
        } else if let base = active.url?.standardizedFileURL.deletingLastPathComponent() {
            resolved = URL(fileURLWithPath: decoded, relativeTo: base).standardizedFileURL
        } else if let root = project?.tree.root {
            resolved = URL(fileURLWithPath: decoded, relativeTo: root).standardizedFileURL
        } else {
            notice = "Cannot resolve relative link: \(decoded)"
            return
        }

        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: resolved.path, isDirectory: &isDir) else {
            notice = "Link target not found: \(decoded)"
            return
        }
        if isDir.boolValue {
            if !FileLocation.open(resolved) {
                notice = "Could not open folder: \(resolved.lastPathComponent)"
            }
        } else {
            open([resolved])
        }
    }
}

/// Launch the desktop file manager or browser via `xdg-open`. Same shape as
/// `FileDialog`: a subprocess, not Yoga, not a draw list.
private enum FileLocation {
    static func open(_ url: URL) -> Bool {
        openTarget(url.path)
    }

    static func openTarget(_ target: String) -> Bool {
        guard let xdgOpen = which("xdg-open") else { return false }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: xdgOpen)
        process.arguments = [target]
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
            return true
        } catch {
            return false
        }
    }

    private static func which(_ binary: String) -> String? {
        for dir in (ProcessInfo.processInfo.environment["PATH"] ?? "")
            .split(separator: ":")
        {
            let candidate = "\(dir)/\(binary)"
            if FileManager.default.isExecutableFile(atPath: candidate) {
                return candidate
            }
        }
        return nil
    }
}
