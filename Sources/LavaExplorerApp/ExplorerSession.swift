import Foundation
import LavaArchive
import LavaExplorerCore
import LavaHost
import LavaRemote
import LavaShell
import LavaSystem
import LavaUI
import Observation

/// The folders on screen, how they are laid out in panes, and which row is
/// selected where.
///
/// Opening a file leaves this process: the desktop's saved handler,
/// the same way the editor reveals a path. Opening a folder stays here.
///
/// Every command without a pane of its own — a key, a menu item, a toolbar
/// button — acts on the **active** pane. A press anywhere inside a pane makes
/// it active before the press itself runs (`.onAnyPress`), which is what lets
/// the rest of this file keep talking about "the current tab".
///
/// Unchecked `Sendable` for the reason LavaView's session is: every property
/// is read and written on the frame loop, and the work that leaves it — a
/// copy, a delete, an extraction — hands its result back through
/// `MainQueue.async`.
@Observable
final class ExplorerSession: @unchecked Sendable {
    /// Every change to which folders are on screen passes through here, which
    /// makes it the one place the watcher can be kept in step with them.
    var layout: PaneLayout {
        didSet {
            reconcileTabStripPositions(from: oldValue)
            syncWatches()
            applyRememberedViews()
            saveProfile()
        }
    }
    var notice: String?
    var profiles: ExplorerProfiles
    var profilePickerExpanded = false
    var profileDraft: String?
    @ObservationIgnored private var loadingProfile = true

    var sidebarFraction: Float = 0.22 { didSet { saveProfile() } }
    var placesExpanded = true { didSet { saveProfile() } }
    var favoritesExpanded = true { didSet { saveProfile() } }
    var serversExpanded = true { didSet { saveProfile() } }
    var devicesExpanded = true { didSet { saveProfile() } }
    var devices: [DiskVolume] = []
    var devicesLoaded = false
    var devicesError: String?
    var deviceBusy: String?
    @ObservationIgnored var deviceMonitor: DeviceMonitor?
    var favorites: [String] = [] { didSet { saveProfile() } }

    private static func loadProfiles() -> ExplorerProfiles {
        if let saved = AppSettings.value(forKey: "profiles", as: ExplorerProfiles.self), saved.isValid {
            return saved
        }
        // Keep the existing setup as Home on the first launch with profiles.
        var home = ExplorerProfile(name: "Home")
        home.workspace = AppSettings.value(forKey: "workspace", as: PaneLayout.Workspace.self)
        home.sidebarFraction = Float(AppSettings.double(forKey: "sidebarFraction") ?? 0.22)
        home.placesExpanded = AppSettings.bool(forKey: "placesExpanded") ?? true
        home.favoritesExpanded = AppSettings.bool(forKey: "favoritesExpanded") ?? true
        home.serversExpanded = AppSettings.bool(forKey: "serversExpanded") ?? true
        home.favorites = AppSettings.value(forKey: "favoritePaths", as: [String].self) ?? []
        home.servers = Self.loadServers().map(\.string)
        home.folderViews = AppSettings.value(forKey: "folderViews", as: FolderViewMemory.self) ?? FolderViewMemory()
        return ExplorerProfiles(initial: home)
    }

    func saveProfile() {
        guard !loadingProfile else { return }
        var profile = profiles.selected
        if chooser == nil { profile.workspace = layout.workspace }
        profile.sidebarFraction = sidebarFraction
        profile.placesExpanded = placesExpanded
        profile.favoritesExpanded = favoritesExpanded
        profile.serversExpanded = serversExpanded
        profile.devicesExpanded = devicesExpanded
        profile.favorites = favorites
        profile.servers = servers.map(\.string)
        profile.folderViews = viewMemory
        guard profile != profiles.selected else { return }
        profiles.update(profile)
        persistProfiles(select: false)
    }

    /// Writes this window's profile into the saved ones, leaving every other
    /// profile as the file has it: another window — the Work explorer on
    /// another workspace — may be showing one of them and have saved since.
    /// Takes back what the file has, so a profile made in that window shows
    /// in this one's menu too. `select` is the user picking this profile,
    /// which makes it the one a workspace with no name opens with.
    private func persistProfiles(select: Bool) {
        let own = profiles.selected
        let mine = profiles
        var merged: ExplorerProfiles?
        AppSettings.update(ExplorerProfiles.self, forKey: "profiles") { disk in
            let next = mine.saving(own, select: select, over: disk)
            merged = next
            return next
        }
        // The list as saved; the choice stays this window's own.
        if var merged, merged.select(id: own.id) { profiles = merged }
    }

    /// Takes in the saved profiles as they are on disk now, keeping this
    /// window's own — shown and not yet saved — as it has them.
    private func refreshProfiles() {
        AppSettings.reload()
        guard let disk = AppSettings.value(forKey: "profiles", as: ExplorerProfiles.self) else { return }
        let own = profiles.selected
        var merged = profiles.saving(own, select: false, over: disk)
        if merged.select(id: own.id) { profiles = merged }
    }

    /// The profile a window opened on `workspace` uses: the one named for it
    /// (`[workspaces]` in `lava.conf`), else the one last picked. Static, for
    /// `main`, which needs it before there is a session — the hand-off to a
    /// running explorer is per profile.
    static func launchProfile(workspaceName: String?) -> ExplorerProfile {
        let profiles = loadProfiles()
        return workspaceName.flatMap { profiles.named($0) } ?? profiles.selected
    }

    private func applyProfileControls() {
        let profile = profiles.selected
        sidebarFraction = profile.sidebarFraction.isFinite ? min(max(profile.sidebarFraction, 0.1), 0.6) : 0.22
        placesExpanded = profile.placesExpanded
        favoritesExpanded = profile.favoritesExpanded
        serversExpanded = profile.serversExpanded
        devicesExpanded = profile.devicesExpanded
        favorites = profile.favorites
        servers = profile.servers.compactMap(RemoteURL.init)
        viewMemory = profile.folderViews
    }

    var canUnmountDevices: Bool {
        !copying && !erasing && !archiveWorkRunning && !transferRunning
            && pendingCopy == nil && pendingTransfer == nil && pendingErase == nil
            && pendingOverwrite == nil && newFolderDraft == nil && renameDraft == nil
            && bulkRenameDraft == nil && compressDraft == nil && passwordRequest == nil
    }

    var canSelectProfile: Bool {
        chooser == nil && deviceBusy == nil && !copying && !erasing && !archiveWorkRunning && !transferRunning
            && pendingCopy == nil && pendingTransfer == nil && pendingErase == nil
            && pendingOverwrite == nil && newFolderDraft == nil && renameDraft == nil
            && bulkRenameDraft == nil && compressDraft == nil && passwordRequest == nil && remoteLogin == nil
            && connectDraft == nil && tabDrag == nil && remoteDrag == nil
            && rightDrag == nil && dropMenu == nil
    }

    func selectProfile(_ id: String) {
        guard id != profiles.selectedID else {
            profilePickerExpanded = false
            return
        }
        guard canSelectProfile else {
            notice = "Finish the current operation before switching profiles"
            return
        }
        saveProfile()
        // The profile as it is saved now, not as this window loaded it:
        // another window may have been showing it and added tabs since.
        refreshProfiles()
        guard profiles.select(id: id) else { return }
        loadingProfile = true
        dismissContext()
        FocusManager.clear()
        viewAppliedAt = [:]
        scrollPositions = [:]
        tabStripPositions = [:]
        gridColumns = [:]
        paneFrames = [:]
        tabFrames = [:]
        cardFrames = [:]
        columnRoom = [:]
        selectAfterFetch = [:]
        ownDrag = []
        dropHover = nil
        collapseOnRelease = nil
        profilePickerExpanded = false
        profileDraft = nil
        notice = nil
        applyProfileControls()
        layout = profiles.selected.workspace.flatMap { PaneLayout(workspace: $0, source: source) }
            ?? PaneLayout(tabs: ExplorerTabs(tab: ExplorerTab.open(id: 1, path: NSHomeDirectory(), source: source)))
        loadingProfile = false
        saveProfile()
        persistProfiles(select: true)
        // Paths handed to "the Work explorer" come here only while this is it.
        if chooser == nil { ExplorerInstance.follow(profile: profiles.selectedID) }
        ViewInvalidation.markDirty()
    }

    func createProfile() {
        guard let name = profileDraft else { return }
        guard canSelectProfile else {
            notice = "Finish the current operation before creating a profile"
            return
        }
        guard profiles.create(name: name) else {
            notice = "Choose a non-empty, unique profile name"
            return
        }
        profileDraft = nil
        selectProfile(profiles.profiles.last!.id)
    }

    func addFavorite(_ path: String) {
        let path = RemoteURL(path)?.string ?? FolderHistory.normalize(path)
        guard !TrashPath.isTrash(path), !favorites.contains(path) else { return }
        favorites.append(path)
        favoritesExpanded = true
    }

    func removeFavorite(_ path: String) {
        favorites.removeAll { $0 == path }
    }

    static func favoriteTitle(_ path: String) -> String {
        if let remote = RemoteURL(path) { return remote.name }
        return path == "/" ? "Computer" : (path as NSString).lastPathComponent
    }
    /// Right-clicked row, and the pane it was in. Nil closes the overlay; the
    /// binding lives here because a `LazyVStack` cell does not keep `@State`
    /// when it unmounts. The pane matters because one folder can be open in
    /// two panes, and the same path would otherwise open two menus.
    var contextEntry: FileEntry?
    var contextPaneID: Int?
    /// Window coordinates of the right-click. `.below` pins the menu to the
    /// row's leading edge; a context menu belongs under the pointer.
    var menuX: Float = 0
    var menuY: Float = 0
    /// Closing the last tab closes the window, the way Explorer does.
    var requestClose: () -> Void = {}

    let places: [Place]
    let applications: [DesktopEntry]
    /// The disk, the Trash as one more folder on it (`trash:///`), and
    /// servers (`sftp://…`), each answered by its own wrapper.
    let source: any FileSource
    /// The server part of `source`: what was fetched, and what failed.
    @ObservationIgnored let remote: RemoteListingSource
    @ObservationIgnored let connections: RemoteConnections
    @ObservationIgnored let logins: RemoteLogins
    let trash: TrashCan
    let openFile: (String) -> Bool
    /// Set when another app started this window as its file picker.
    let chooser: ChooserRequest?
    /// Which of the chooser's filters is showing; switched in place.
    let chooserFilter: FilteredSource.Filter

    init(
        paths: [String],
        source: any FileSource = LocalFileSource(),
        openFile: @escaping (String) -> Bool = OpenLocation.file,
        places: [Place]? = nil,
        trash: TrashCan = TrashCan(),
        chooser: ChooserRequest? = nil,
        workspaceName: String? = nil,
        watchFolders: Bool = true,
        connections: RemoteConnections = .standard(),
        logins: RemoteLogins = RemoteLogins()
    ) {
        var initialProfiles = Self.loadProfiles()
        // Started on the workspace called "Work": the Work profile, for this
        // window. Not saved as the user's choice — `persistProfiles` — so a
        // workspace with no name still opens the profile last picked.
        if chooser == nil, let named = workspaceName.flatMap({ initialProfiles.named($0) }) {
            _ = initialProfiles.select(id: named.id)
        }
        self.profiles = initialProfiles
        let filter = FilteredSource.Filter(
            chooser?.mode == .folder ? .folders : chooser?.filters.first
        )
        let remote = RemoteListingSource(
            base: source, fetch: Self.fetcher(connections: connections, logins: logins)
        )
        let source = TrashListingSource(
            base: FilteredSource(base: remote, filter: filter), trash: trash
        )
        self.remote = remote
        self.connections = connections
        self.logins = logins
        self.servers = Self.loadServers()
        self.chooser = chooser
        self.chooserFilter = filter
        self.saveName = chooser?.suggestedName ?? ""
        self.source = source
        self.trash = trash
        self.openFile = openFile
        self.places = places ?? Places.standard()
        self.applications = Self.loadApplications()
        let first = paths.first ?? NSHomeDirectory()
        var tabs = ExplorerTabs(
            tab: ExplorerTab.open(id: 1, path: first, source: source)
        )
        for path in paths.dropFirst() {
            tabs.open(path: path, source: source)
        }
        if !paths.isEmpty { tabs.select(id: 1) }
        if chooser == nil,
           let saved = initialProfiles.selected.workspace,
           var restored = PaneLayout(workspace: saved, source: source) {
            // A folder asked for on the command line — the panel's Go menu,
            // a file manager's "open folder" — joins the saved tabs rather
            // than replacing them. Replaced, they were gone for good the
            // moment this window closed and saved over them.
            for path in paths { Self.show(path, in: &restored, source: source) }
            self.layout = restored
        } else {
            self.layout = PaneLayout(tabs: tabs)
        }
        applyProfileControls()
        thumbnails.onChange = { [weak self] in
            self?.thumbnailRevision &+= 1
            ViewInvalidation.markDirty()
        }
        if watchFolders {
            watcher = FolderWatcher { [weak self] changed in
                MainQueue.async { [weak self] in self?.foldersChanged(changed) }
            }
            syncWatches()
            startDevices()
        }
        applyRememberedViews()
        loadingProfile = false
        saveProfile()
        if chooser == nil { persistProfiles(select: false) }
        // Last: the callback needs `self`, and a fetch started by the tabs
        // above can land before it is set — which `remoteFolderChanged`
        // makes up for by reloading whatever is showing that folder then.
        remote.onChange = { [weak self] path in
            MainQueue.async { [weak self] in self?.remoteFolderChanged(path) }
        }
    }

    // MARK: - Thumbnails

    /// Made on workers and kept in the shared cache; see `ThumbnailLoader`.
    @ObservationIgnored let thumbnails = ThumbnailLoader()
    /// Bumped when thumbnails arrive, so the rows that asked draw again.
    var thumbnailRevision = 0

    /// What a row draws in place of its glyph, or nil for the glyph. The
    /// first ask queues the work.
    func thumbnail(for entry: FileEntry, size: ThumbnailCache.Size = .normal) -> Thumbnail? {
        // A server's pictures are not on this disk to make a thumbnail of;
        // fetching every one to draw a row is a download nobody asked for.
        if RemoteURL.isRemote(entry.path) { return nil }
        if ThumbnailCache.drawsItself(entry) { return Thumbnail(path: entry.path) }
        _ = thumbnailRevision
        return thumbnails.thumbnail(for: entry, size: size)
    }

    // MARK: - View mode

    var viewMode: FileViewMode { tabSet.current.viewMode }

    /// List or icons, for the current tab; tabs opened from it follow. Also
    /// remembered for the folder, so it opens this way again — see
    /// `FolderViewMemory`.
    func setViewMode(_ mode: FileViewMode) {
        dismissContext()
        guard viewMode != mode else { return }
        tabSet.updateCurrent { $0.viewMode = mode }
        rememberView(mode, for: listing.path)
        ViewInvalidation.markDirty()
    }

    @ObservationIgnored private var viewMemory = FolderViewMemory()
    /// The folder each tab was in when its remembered view was last looked
    /// up, so arriving somewhere applies the memory once and switching away
    /// from it afterwards is not undone on the next change to `layout`.
    @ObservationIgnored private var viewAppliedAt: [Int: String] = [:]

    private func rememberView(_ mode: FileViewMode, for folder: String) {
        // Not the Trash: it is not a folder anybody chose a view for so much
        // as a place things pass through, and its path is not on disk.
        guard folder.hasPrefix("/") else { return }
        viewMemory.remember(mode, for: folder)
        saveProfile()
    }

    /// A tab that has arrived in a folder with a remembered view takes it.
    /// Run from `layout`'s `didSet`, which every way of arriving somewhere —
    /// a click, Back, a new tab, the address bar — passes through.
    private func applyRememberedViews() {
        var changes: [Int: FileViewMode] = [:]
        for pane in layout.panes {
            for tab in pane.tabs.tabs where viewAppliedAt[tab.id] != tab.listing.path {
                viewAppliedAt[tab.id] = tab.listing.path
                if let mode = viewMemory.mode(for: tab.listing.path), mode != tab.viewMode {
                    changes[tab.id] = mode
                }
            }
        }
        guard !changes.isEmpty else { return }
        layout.updateAllTabs { tab in
            if let mode = changes[tab.id] { tab.viewMode = mode }
        }
    }

    /// A moved or renamed folder keeps its view, and so do the folders in it.
    private func rebaseRememberedViews(from old: String, to new: String) {
        let before = viewMemory
        viewMemory.rebase(from: old, to: new)
        if viewMemory != before { saveProfile() }
    }

    /// Columns the icon view has in each pane, from its width — so Up and
    /// Down move a row of tiles rather than one.
    @ObservationIgnored private var gridColumns: [Int: Int] = [:]

    /// The same sum `LazyVGrid` does with the same numbers.
    func noteGridWidth(_ paneID: Int, _ width: Float) {
        gridColumns[paneID] = max(
            1, Int((width + TileMetrics.spacing) / (TileMetrics.width + TileMetrics.spacing))
        )
    }

    /// Up and Down: a row in the list, a row of tiles in the icon view.
    func moveVertically(by rows: Int, extending: Bool = false) {
        let columns = viewMode == .icons ? (gridColumns[layout.activePaneID] ?? 1) : 1
        moveSelection(by: rows * columns, extending: extending)
    }

    // MARK: - Watching

    /// Tells the session when a folder on screen changes on disk; see
    /// `FolderWatcher`. Nil when inotify is unavailable — Ctrl+R still works.
    @ObservationIgnored private var watcher: FolderWatcher?

    /// What the watcher should be watching: every folder any tab is on. The
    /// Trash is its home `files` folder, where everything thrown away from
    /// the home drive goes; a trash on another drive is not watched.
    private func syncWatches() {
        var folders = Set<String>()
        for pane in layout.panes {
            for tab in pane.tabs.tabs {
                let path = tab.listing.path
                if TrashPath.isTrash(path) {
                    folders.insert(trash.home.files)
                } else if path.hasPrefix("/") {
                    folders.insert(path)
                }
            }
        }
        watcher?.watch(folders)
        // The same set is what thumbnails are still wanted for.
        thumbnails.retain(folders: folders)
    }

    /// Reloads every tab on a folder that changed. A reload keeps the
    /// selection on the rows that are still there, so a file appearing beside
    /// the one being looked at moves nothing.
    private func foldersChanged(_ folders: Set<String>) {
        let source = self.source
        for folder in folders {
            if folder == trash.home.files {
                layout.updateTabs(showing: TrashPath.uri) { $0.reload(from: source) }
            }
            layout.updateTabs(showing: folder) { $0.reload(from: source) }
        }
        ViewInvalidation.markDirty()
    }

    convenience init(
        path: String,
        source: any FileSource = LocalFileSource(),
        openFile: @escaping (String) -> Bool = OpenLocation.file,
        places: [Place]? = nil
    ) {
        self.init(paths: [path], source: source, openFile: openFile, places: places)
    }

    /// The active pane's tabs.
    var tabSet: ExplorerTabs {
        get { layout.activeTabs }
        set { layout.activeTabs = newValue }
    }

    var history: FolderHistory { tabSet.current.history }
    var listing: FolderListing { tabSet.current.listing }
    var selected: String? { tabSet.current.selected }
    var showHidden: Bool { tabSet.current.showHidden }
    var sort: FileSort { tabSet.current.sort }
    var sortDescending: Bool { tabSet.current.sortDescending }
    var title: String { tabSet.current.title }

    /// Address bar. Independent of `history.path` while it is being edited,
    /// so typing does not navigate a character at a time.
    var pathDraft: String {
        get { tabSet.current.pathDraft }
        set { tabSet.updateCurrent { $0.pathDraft = newValue } }
    }

    var selectedIndex: Int? {
        guard let selected else { return nil }
        return listing.entries.firstIndex { $0.path == selected }
    }

    var selectedEntry: FileEntry? {
        guard let selected else { return nil }
        return listing.entries.first { $0.path == selected }
    }

    /// What an operation acts on: every selected row, in list order.
    var selectedEntries: [FileEntry] { tabSet.current.selectedEntries }

    /// The selection if `entry` is in it, otherwise `entry` alone — a
    /// right-click on a row outside the selection is about that row.
    func targets(for entry: FileEntry) -> [FileEntry] {
        let selection = selectedEntries
        return selection.contains(entry) ? selection : [entry]
    }

    var status: String {
        if let notice { return notice }
        if let error = listing.error { return error }
        let folders = listing.folderCount
        let files = listing.fileCount
        var parts: [String] = []
        if folders > 0 {
            parts.append(folders == 1 ? "1 folder" : "\(folders) folders")
        }
        if files > 0 {
            parts.append(files == 1 ? "1 file" : "\(files) files")
        }
        if parts.isEmpty { parts.append("Empty") }
        let count = tabSet.current.selection.count
        if count > 1 {
            parts.append("\(count) selected")
        } else if let entry = selectedEntry {
            parts.append(entry.name)
            // Where Restore would put it, which the list has no column for.
            if inTrash, let item = trash.item(trashedPath: entry.path) {
                parts.append("from \(item.originalFolder)")
            }
        }
        return parts.joined(separator: " · ")
    }

    // MARK: - Panes

    func activatePane(_ id: Int) {
        guard layout.activePaneID != id else { return }
        layout.activate(pane: id)
        ViewInvalidation.markDirty()
    }

    /// The pane whose address bar has the keyboard, or nil when none does.
    /// Mirrored both ways by the field's `.focused`: a click into the field
    /// sets it, a click into the files clears it, and setting it is how
    /// Ctrl+L and Escape move the keyboard.
    var editingPathPane: Int?

    /// `editingPathPane` as one pane's field sees it.
    func pathFocus(in paneID: Int) -> Binding<Bool> {
        Binding(
            get: { [unowned self] in editingPathPane == paneID },
            set: { [unowned self] editing in
                if editing {
                    editingPathPane = paneID
                } else if editingPathPane == paneID {
                    editingPathPane = nil
                }
            }
        )
    }

    /// One pane's address bar, which is not necessarily the active one's: a
    /// field shows what its own pane is on.
    func pathDraft(in paneID: Int) -> String {
        layout.pane(id: paneID)?.tabs.current.pathDraft ?? ""
    }

    func setPathDraft(_ value: String, in paneID: Int) {
        layout.updatePane(id: paneID) { pane in
            pane.tabs.updateCurrent { $0.pathDraft = value }
        }
    }

    func splitFraction(_ splitID: Int) -> Binding<Float> {
        Binding(
            get: { [unowned self] in layout.fraction(split: splitID) ?? 0.5 },
            set: { [unowned self] in layout.setFraction(split: splitID, $0) }
        )
    }

    // MARK: - Column widths

    /// One set of widths for every pane, the way a file manager keeps its
    /// columns per window rather than per folder.
    var columns = ListColumns()
    /// The edge being dragged, and the widths when the drag began: the drag
    /// reports a translation from its start, so it is applied to those.
    var columnDrag: ListColumns.Edge?
    @ObservationIgnored private var columnsAtDragStart = ListColumns()
    /// Each pane's header width, spacing and padding already taken out.
    @ObservationIgnored private var columnRoom: [Int: Float] = [:]

    func noteColumnRoom(_ paneID: Int, _ width: Float) {
        columnRoom[paneID] = width
    }

    func dragColumnEdge(_ edge: ListColumns.Edge, in paneID: Int, _ value: DragGestureValue) {
        switch value.phase {
        case .began:
            columnsAtDragStart = columns
            columnDrag = edge
        case .changed, .ended:
            guard columnDrag == edge else { return }
            let next = columnsAtDragStart.dragging(
                edge, by: value.translationX, nameRoom: columnRoom[paneID]
            )
            if next != columns { columns = next }
            if value.phase == .ended { columnDrag = nil }
        }
    }

    // MARK: - Dragging a tab

    /// Where a dragged tab would land: into `paneID`, or into a new pane on
    /// `side` of it. Over a strip, `gap` is the place among its tabs and
    /// `caretX` the window x the preview marks it at.
    struct TabDropTarget: Equatable {
        var paneID: Int
        var side: PaneSide?
        var gap: Int? = nil
        var caretX: Float? = nil
    }

    struct TabDrag: Equatable {
        var tabID: Int
        var title: String
        /// Nil over anywhere a drop would do nothing — outside every pane, or
        /// into the pane the tab is already in.
        var target: TabDropTarget?
    }

    /// Observed, and written only when the target changes: the drop preview
    /// is drawn from it. The ghost that follows the pointer is redrawn on
    /// every move without it.
    var tabDrag: TabDrag?
    /// Where each pane and each tab was laid out, reported by the views
    /// themselves. Not observed — they change on layout, and nothing is drawn
    /// from them directly.
    @ObservationIgnored var paneFrames: [Int: PaneRect] = [:]
    @ObservationIgnored private(set) var tabFrames: [Int: PaneRect] = [:]
    /// Each pane's card, for the tab strip to draw the active pane's ring
    /// from: see `ExplorerTabs`.
    @ObservationIgnored private(set) var cardFrames: [Int: CanvasFrame] = [:]

    /// Each pane's width, observed: what the pane drops when it is narrow —
    /// the Size column, the time, the middle of its address — is decided in
    /// `body`, and a split or a dragged divider changes it with no other
    /// state changing. Written only when it moves, so a layout pass that
    /// reports the same width does not ask for another.
    private(set) var paneWidths: [Int: Float] = [:]

    func notePaneFrame(_ paneID: Int, _ frame: CanvasFrame) {
        paneFrames[paneID] = PaneRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h)
        if abs((paneWidths[paneID] ?? -1) - frame.w) >= 1 { paneWidths[paneID] = frame.w }
    }

    func noteCardFrame(_ paneID: Int, _ frame: CanvasFrame) {
        cardFrames[paneID] = frame
    }

    func noteTabFrame(_ tabID: Int, _ frame: CanvasFrame) {
        tabFrames[tabID] = PaneRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h)
    }

    func dragTab(_ tabID: Int, _ value: DragGestureValue) {
        switch value.phase {
        case .began:
            guard let tab = layout.tab(id: tabID) else { return }
            dismissContext()
            // A strip the wheel scrolled has moved its tabs without a layout
            // pass, so their frames are where they were before it scrolled.
            // One pass puts them right before the pointer asks where a gap is.
            ViewInvalidation.markNeedsLayout()
            tabDrag = TabDrag(
                tabID: tabID, title: tab.title,
                target: dropTarget(for: tabID, x: value.x, y: value.y)
            )
        case .changed:
            guard var drag = tabDrag, drag.tabID == tabID else { return }
            let target = dropTarget(for: tabID, x: value.x, y: value.y)
            guard target != drag.target else { return }
            drag.target = target
            tabDrag = drag
        case .ended:
            guard let drag = tabDrag, drag.tabID == tabID else { return }
            tabDrag = nil
            if let target = drag.target {
                if let side = target.side {
                    layout.splitTab(tabID, beside: target.paneID, on: side)
                } else {
                    layout.moveTab(tabID, to: target.paneID, gap: target.gap)
                }
                // A pane or tab that has gone must not still be aimed at by a
                // stale frame the next time a tab is dragged.
                let livePanes = Set(layout.panes.map(\.id))
                paneFrames = paneFrames.filter { livePanes.contains($0.key) }
                cardFrames = cardFrames.filter { livePanes.contains($0.key) }
                let liveTabs = Set(layout.panes.flatMap { $0.tabs.tabs.map(\.id) })
                tabFrames = tabFrames.filter { liveTabs.contains($0.key) }
            }
            ViewInvalidation.markDirty()
        }
    }

    private func dropTarget(for tabID: Int, x: Float, y: Float) -> TabDropTarget? {
        for pane in layout.panes {
            guard let rect = paneFrames[pane.id], rect.contains(x: x, y: y) else {
                continue
            }
            if y < rect.y + PaneChrome.stripHeight {
                return stripTarget(for: tabID, in: pane, rect: rect, x: x)
            }
            let side = PaneDropZone.side(
                atX: x, y: y, in: rect, stripHeight: PaneChrome.stripHeight
            )
            guard layout.canDrop(tab: tabID, on: pane.id, side: side) else { return nil }
            return TabDropTarget(paneID: pane.id, side: side)
        }
        return nil
    }

    /// Over a pane's strip: a place among its tabs — a reorder in the tab's
    /// own pane, a position in another's.
    private func stripTarget(
        for tabID: Int, in pane: ExplorerPane, rect: PaneRect, x: Float
    ) -> TabDropTarget? {
        let spans = pane.tabs.tabs.compactMap { tabFrames[$0.id] }.map { (x: $0.x, w: $0.w) }
        // Every tab has to have reported, or the count is off and so is every
        // gap after the one that did not. Into the pane is still a fair answer.
        guard spans.count == pane.tabs.tabs.count else {
            guard layout.canDrop(tab: tabID, on: pane.id, side: nil) else { return nil }
            return TabDropTarget(paneID: pane.id, side: nil)
        }
        let gap = PaneDropZone.gap(atX: x, tabSpans: spans)
        guard layout.canDrop(tab: tabID, on: pane.id, side: nil, gap: gap) else { return nil }
        // In the middle of the spacing between two tabs, or just past the last.
        let caret: Float
        if gap < spans.count {
            caret = spans[gap].x - 2
        } else if let last = spans.last {
            caret = last.x + last.w + 2
        } else {
            caret = rect.x + 4
        }
        return TabDropTarget(
            paneID: pane.id, side: nil, gap: gap,
            caretX: min(max(caret, rect.x + 2), rect.x + rect.w - 2)
        )
    }

    // MARK: - Navigation

    func go(_ path: String) {
        dismissContext()
        notice = nil
        // A password typed into an address is used, and goes no further.
        let trimmed = takePassword(from: path.trimmingCharacters(in: .whitespacesAndNewlines))
        guard !trimmed.isEmpty else { return }
        let landing = FolderHistory.landing(argument: trimmed, source: source)
        move { tab, scroll, source in
            tab.open(landing.directory, select: landing.select, scroll: scroll, source: source)
        }
    }

    func goBack() {
        guard history.canGoBack else { return }
        move { tab, scroll, source in tab.back(scroll: scroll, source: source) }
    }

    func goForward() {
        guard history.canGoForward else { return }
        move { tab, scroll, source in tab.forward(scroll: scroll, source: source) }
    }

    /// To the parent, with the folder just left selected in it.
    func goUp() {
        guard history.canGoUp else { return }
        move { tab, scroll, source in tab.up(scroll: scroll, source: source) }
    }

    /// Runs a move of the active tab, handing it where the list is scrolled
    /// so the folder being left is remembered as it was, then puts the list
    /// wherever the move says.
    private func move(
        _ body: (inout ExplorerTab, Float, any FileSource) -> ExplorerTab.ScrollLanding?
    ) {
        pendingRowClick = nil
        dismissContext()
        notice = nil
        // Leaving the folder leaves the name that was being typed for it.
        if newFolderDraft?.tabID == tabSet.currentID { cancelNewFolder() }
        if renameDraft?.tabID == tabSet.currentID { cancelRename() }
        if bulkRenameDraft?.tabID == tabSet.currentID { cancelBulkRename() }
        let tabID = tabSet.currentID
        let position = scrollPosition(for: tabID)
        let source = self.source
        var landing: ExplorerTab.ScrollLanding?
        tabSet.updateCurrent { tab in landing = body(&tab, position.offset, source) }
        switch landing {
        case .offset(let offset)?:
            position.scroll(to: offset)
        case .top?:
            position.scrollToTop()
        case .reveal?:
            // A few rows of the parent above it, so it reads as "here is where
            // you were" rather than a row pinned to the top edge. By index,
            // because every row is the same height and nothing has to be
            // measured for it.
            if let index = selectedIndex {
                let row = FileListMetrics.rowHeight
                position.scroll(to: max(0, Float(index - 3) * row))
            }
        case nil:
            break
        }
        ViewInvalidation.markDirty()
    }

    /// One per tab, so each keeps its own place in its list — and follows
    /// the tab into another pane. Not observed: it changes every frame of a
    /// scroll, and nothing is drawn from it.
    @ObservationIgnored private var scrollPositions: [Int: ScrollPosition] = [:]

    func scrollPosition(for tabID: Int) -> ScrollPosition {
        if let position = scrollPositions[tabID] { return position }
        let position = ScrollPosition()
        scrollPositions[tabID] = position
        return position
    }

    @ObservationIgnored private var tabStripPositions: [Int: ScrollPosition] = [:]

    func tabStripPosition(for paneID: Int) -> ScrollPosition {
        if let position = tabStripPositions[paneID] { return position }
        let position = ScrollPosition()
        tabStripPositions[paneID] = position
        return position
    }

    private func reconcileTabStripPositions(from previous: PaneLayout) {
        guard !tabStripPositions.isEmpty else { return }
        let oldPanes = previous.panes
        let panes = layout.panes
        let removedPane = oldPanes.contains { old in !panes.contains { $0.id == old.id } }
        for old in oldPanes {
            guard let position = tabStripPositions[old.id] else { continue }
            guard let pane = panes.first(where: { $0.id == old.id }) else {
                tabStripPositions[old.id] = nil
                continue
            }
            // Clamp in the layout that removes the tab or widens the pane,
            // before the renderer sees the new tab row and plus button.
            if removedPane || pane.tabs.tabs.count < old.tabs.tabs.count {
                position.scroll(to: position.offset)
            }
        }
    }

    func goHome() {
        go(NSHomeDirectory())
    }

    func reload() {
        let source = self.source
        // A server's folder is fetched again; the disk's is read again anyway.
        remote.invalidate(listing.path)
        tabSet.updateCurrent { $0.reload(from: source) }
        ViewInvalidation.markDirty()
    }

    func toggleHidden() {
        tabSet.updateCurrent { $0.showHidden.toggle() }
        reload()
    }

    func setSort(_ next: FileSort) {
        tabSet.updateCurrent { tab in
            if tab.sort == next {
                tab.sortDescending.toggle()
            } else {
                tab.sort = next
                tab.sortDescending = false
            }
        }
        reload()
        dismissContext()
    }

    // MARK: - Tabs

    func selectTab(id: Int) {
        dismissContext()
        layout.selectTab(id)
        ViewInvalidation.markDirty()
    }

    /// A folder handed over by a second launch (`ExplorerInstance`): shown
    /// here, in a tab of its own unless one already shows it.
    func showHandedOver(_ paths: [String]) {
        dismissContext()
        for path in paths { Self.show(path, in: &layout, source: source) }
        syncWatches()
        ViewInvalidation.markDirty()
    }

    /// Selects a tab of the active pane that shows `path`, or opens one.
    static func show(_ path: String, in layout: inout PaneLayout, source: any FileSource) {
        let wanted = FolderHistory.normalize(path)
        if let tab = layout.activeTabs.tabs.first(where: { $0.history.path == wanted }) {
            layout.activeTabs.select(id: tab.id)
        } else {
            layout.openTab(path: wanted, source: source)
        }
    }

    func newTab(path: String? = nil) {
        dismissContext()
        layout.openTab(path: path ?? NSHomeDirectory(), source: source)
        ViewInvalidation.markDirty()
    }

    /// The status bar's Dual pane switch. One pane: the folder it shows
    /// opens again in a second pane on its right. More than one: every tab
    /// moves into the active pane, and the others close as they empty.
    func toggleDualPane() {
        dismissContext()
        let target = layout.activePaneID
        if layout.panes.count > 1 {
            for pane in layout.panes where pane.id != target {
                for tab in pane.tabs.tabs {
                    layout.moveTab(tab.id, to: target)
                }
            }
            layout.activate(pane: target)
        } else {
            layout.openTab(path: listing.path, source: source)
            layout.splitTab(layout.activePane.tabs.currentID, beside: target, on: .right)
        }
        // Frames of panes and tabs that have gone must not be aimed at.
        let livePanes = Set(layout.panes.map(\.id))
        paneFrames = paneFrames.filter { livePanes.contains($0.key) }
        ViewInvalidation.markDirty()
    }

    /// What the status bar's tag says the shown folder is on.
    var deviceLabel: String {
        let path = listing.path
        if TrashPath.isTrash(path) { return "Trash" }
        if let url = RemoteURL(path) {
            return "\(url.server.scheme.rawValue.uppercased()) · \(url.server.host)"
        }
        if let id = DiskVolume.selected(in: devices, path: path),
           let volume = devices.first(where: { $0.id == id }) {
            return "\(volume.title) · \(volume.mountPoint ?? "")"
        }
        return "Computer · /"
    }

    func closeTab(id: Int) {
        dismissContext()
        if !layout.closeTab(id) {
            requestClose()
            return
        }
        ViewInvalidation.markDirty()
    }

    func cycleTab(by delta: Int) {
        dismissContext()
        tabSet.cycle(by: delta)
        ViewInvalidation.markDirty()
    }

    // MARK: - Selection

    func select(_ entry: FileEntry) {
        notice = nil
        tabSet.updateCurrent { $0.selected = entry.path }
        ViewInvalidation.markDirty()
    }

    /// A press on a row that is one of several selected: the rest stay
    /// selected until the release, so the press can still become a drag of
    /// all of them. Cleared when that drag starts.
    @ObservationIgnored private var collapseOnRelease: String?

    @ObservationIgnored private var pendingRowClick: (
        path: String, tabID: Int, point: (x: Float, y: Float), time: TimeInterval
    )?

    func press(_ entry: FileEntry, mods: Int32, button: Int32) {
        let previous = pendingRowClick
        pendingRowClick = nil
        if button == PointerButton.right {
            rightPress(entry)
            return
        }
        // Middle-click opens a folder in a new tab, as in a browser.
        if button == PointerButton.middle {
            if entry.isDirectory { newTab(path: entry.path) }
            return
        }
        guard button == PointerButton.left else { return }

        dismissContext()
        notice = nil
        let control = KeyMods.contains(mods, KeyMods.control)
        let shift = KeyMods.contains(mods, KeyMods.shift)
        let path = entry.path
        if !control, !shift {
            let point = PointerState.window
            let time = ProcessInfo.processInfo.systemUptime
            let tabID = tabSet.currentID
            // Opening a row consumes the pair. A different row may now
            // occupy the same spot, or the same file may still be visible.
            if let previous, previous.path == path, previous.tabID == tabID,
               time - previous.time <= ClickCounter.interval,
               abs(point.x - previous.point.x) <= ClickCounter.slop,
               abs(point.y - previous.point.y) <= ClickCounter.slop {
                tabSet.updateCurrent { $0.selected = path }
                activate()
                return
            }
            pendingRowClick = (path, tabID, point, time)
        }
        let order = listing.entries.map(\.path)
        tabSet.updateCurrent { tab in
            if shift {
                tab.selection.extend(to: path, in: order, adding: control)
            } else if control {
                tab.selection.toggle(path)
            } else if tab.selection.contains(path), tab.selection.count > 1 {
                collapseOnRelease = path
                PointerRelease.next { [weak self] in self?.collapse(to: path) }
            } else {
                tab.selected = path
            }
        }
        // Save: a file clicked is a name to save over, as in every picker.
        if chooser?.mode == .save, !entry.isDirectory, !control, !shift {
            saveName = entry.name
        }
        ViewInvalidation.markDirty()
    }

    private func collapse(to path: String) {
        guard collapseOnRelease == path else { return }
        collapseOnRelease = nil
        tabSet.updateCurrent { $0.selected = path }
        ViewInvalidation.markDirty()
    }

    func selectAll() {
        dismissContext()
        let order = listing.entries.map(\.path)
        tabSet.updateCurrent { $0.selection.selectAll(order) }
        ViewInvalidation.markDirty()
    }

    func clearSelection() {
        tabSet.updateCurrent { $0.selection.clear() }
        ViewInvalidation.markDirty()
    }

    func openContext(_ entry: FileEntry) {
        MimeApps.invalidateDefaults()
        notice = nil
        collapseOnRelease = nil
        // Right-clicking one of the selected rows is about all of them;
        // any other row is selected alone first.
        if !tabSet.current.selection.contains(entry.path) {
            tabSet.updateCurrent { $0.selected = entry.path }
        }
        let pointer = PointerState.window
        menuX = pointer.x
        menuY = pointer.y
        contextEntry = entry
        contextPaneID = layout.activePaneID
        ViewInvalidation.markDirty()
    }

    func dismissContext() {
        guard contextEntry != nil else { return }
        contextEntry = nil
        contextPaneID = nil
        ViewInvalidation.markDirty()
    }

    /// Up/Down move the lead row; with `extending` (Shift) the selection
    /// runs from the anchor to wherever the lead lands.
    func moveSelection(by step: Int, extending: Bool = false) {
        guard !listing.entries.isEmpty else { return }
        let current = selectedIndex ?? (step > 0 ? -1 : listing.entries.count)
        let next = min(max(0, current + step), listing.entries.count - 1)
        let path = listing.entries[next].path
        let order = listing.entries.map(\.path)
        tabSet.updateCurrent { tab in
            if extending {
                tab.selection.extend(to: path, in: order)
            } else {
                tab.selected = path
            }
        }
        ViewInvalidation.markDirty()
    }

    /// Folder → navigate. File → the desktop's handler.
    func activate() {
        guard let entry = selectedEntry else { return }
        notice = nil
        if entry.isDirectory {
            go(entry.path)
            return
        }
        // Picking, not opening: a file the app asked for is the answer.
        if let chooser {
            if chooser.mode == .save {
                saveName = entry.name
                confirmChoice()
            } else {
                confirmChoice()
            }
            return
        }
        // Fetched first, then opened from here like any other file.
        if RemoteURL.isRemote(entry.path) {
            openRemote(entry) { [weak self] local in self?.openFile(local) ?? false }
            return
        }
        // An archive opens the way Archive Utility opens one: into a folder
        // beside it. Open With is still on the menu for anything else.
        if !inTrash, ArchiveUnpacker.looksLikeArchive(entry) {
            extractHere([entry])
            return
        }
        if openFile(entry.path) {
            return
        }
        notice = "Could not open \(entry.name)"
        ViewInvalidation.markDirty()
    }

    /// One path per line for several rows; the folder itself for none.
    func copySelectedPath() {
        let paths = selectedEntries.map(\.path)
        ClipboardBridge.write(paths.isEmpty ? listing.path : paths.joined(separator: "\n"))
        notice = paths.count > 1 ? "Copied \(paths.count) paths" : "Copied path"
        dismissContext()
        ViewInvalidation.markDirty()
    }

    func mimeType(of entry: FileEntry) -> String {
        MimeApps.type(of: entry.path, isDirectory: entry.isDirectory)
    }

    /// Apps that claimed this type, or — if none did — every app that takes
    /// a file, so the list is never a dead end.
    func handlers(for entry: FileEntry) -> [DesktopEntry] {
        let mime = mimeType(of: entry)
        let matching = applications.filter { $0.handles(mime) }
            .sorted { $0.name.lowercased() < $1.name.lowercased() }
        if !matching.isEmpty { return matching }
        let takers = applications.filter(\.acceptsFiles)
            .sorted { $0.name.lowercased() < $1.name.lowercased() }
        return takers.isEmpty ? applications : takers
    }

    func open(_ entry: FileEntry, with app: DesktopEntry) {
        dismissContext()
        if entry.isDirectory, app.id == "LavaExplorer" {
            go(entry.path)
            return
        }
        if RemoteURL.isRemote(entry.path) {
            guard !entry.isDirectory else {
                notice = "Only LavaExplorer opens a folder on a server"
                ViewInvalidation.markDirty()
                return
            }
            openRemote(entry) { local in app.launch(files: [local]) }
            return
        }
        if app.launch(files: [entry.path]) {
            if !entry.isDirectory {
                LavaHost.noteOpened(entry.path, appId: "LavaExplorer")
            }
            return
        }
        notice = "Could not open with \(app.name)"
        ViewInvalidation.markDirty()
    }

    func setDefault(_ app: DesktopEntry, for entry: FileEntry) {
        let mime = mimeType(of: entry)
        dismissContext()
        if app.id == "LavaExplorer" {
            _ = Self.installUserDesktopEntry()
        }
        if MimeApps.setDefault(app.desktopFileId, for: mime) {
            notice = "\(app.name) opens \(mime) now"
        } else {
            notice = "Could not set the default application"
        }
        ViewInvalidation.markDirty()
    }

    /// Installed apps, plus this process when it has no desktop file yet —
    /// a `swift run` session still has to appear in Open With / Set Default.
    private static func loadApplications() -> [DesktopEntry] {
        var apps = DesktopEntry.installed()
        guard !apps.contains(where: { $0.id == "LavaExplorer" }) else { return apps }
        apps.append(DesktopEntry(
            id: "LavaExplorer",
            name: "LavaExplorer",
            genericName: "File Manager",
            comment: "",
            icon: "lava-explorer",
            exec: "\(Self.executablePath()) %F",
            workingDirectory: "",
            terminal: false,
            categories: ["System", "FileManager"],
            keywords: [],
            mimeTypes: ["inode/directory"],
            startupWMClass: "LavaExplorer"
        ))
        return apps
    }

    /// A user-level `.desktop` so `xdg-mime default` has something to name
    /// after a `swift run`, not only after `packaging/install.sh`.
    @discardableResult
    private static func installUserDesktopEntry() -> Bool {
        let home = NSHomeDirectory()
        let directory = home + "/.local/share/applications"
        let path = directory + "/LavaExplorer.desktop"
        let bin = executablePath()
        let body = """
            [Desktop Entry]
            Type=Application
            Name=LavaExplorer
            GenericName=File Manager
            Exec=\(bin) %F
            TryExec=\(bin)
            Icon=lava-explorer
            Terminal=false
            Categories=System;FileManager;
            MimeType=inode/directory;
            StartupWMClass=LavaExplorer
            """
        do {
            try FileManager.default.createDirectory(
                atPath: directory, withIntermediateDirectories: true
            )
            try body.write(toFile: path, atomically: true, encoding: .utf8)
            return true
        } catch {
            return false
        }
    }

    private static func executablePath() -> String {
        let raw = CommandLine.arguments[0]
        if raw.hasPrefix("/") { return raw }
        let cwd = FileManager.default.currentDirectoryPath
        return ((cwd as NSString).appendingPathComponent(raw) as NSString)
            .standardizingPath
    }

    func stub(_ verb: String) {
        dismissContext()
        notice = "\(verb) is not implemented yet"
        ViewInvalidation.markDirty()
    }

    func defaultHandlerId(for entry: FileEntry) -> String? {
        MimeApps.preferredApplication(for: mimeType(of: entry), applications: applications)?.desktopFileId
    }

    func performContext(_ id: String, entry: FileEntry) {
        if id.hasPrefix("ctx.open-with.") {
            let appId = String(id.dropFirst("ctx.open-with.".count))
            if let app = applications.first(where: { $0.id == appId }) {
                open(entry, with: app)
            }
            return
        }
        if id.hasPrefix("ctx.set-default.") {
            let appId = String(id.dropFirst("ctx.set-default.".count))
            if let app = applications.first(where: { $0.id == appId }) {
                setDefault(app, for: entry)
            }
            return
        }
        switch id {
        case "ctx.open":
            tabSet.updateCurrent { $0.selected = entry.path }
            dismissContext()
            activate()
        case "ctx.open-tab":
            dismissContext()
            if entry.isDirectory { newTab(path: entry.path) }
        case "ctx.terminal":
            openTerminal(in: entry.isDirectory ? entry.path : listing.path)
        case "ctx.favorite":
            if entry.isDirectory { addFavorite(entry.path) }
            dismissContext()
        case "ctx.copy-path":
            copySelectedPath()
        case "ctx.download":
            dismissContext()
            download(targets(for: entry), into: Self.downloadsFolder())
        case "ctx.copy":
            dismissContext()
            copyToClipboard(targets(for: entry), cut: false)
        case "ctx.cut":
            dismissContext()
            copyToClipboard(targets(for: entry), cut: true)
        case "ctx.paste":
            dismissContext()
            // On a folder, into it — Explorer's rule; on a file, beside it.
            if entry.isDirectory {
                paste(into: entry.path, title: entry.name)
            } else {
                paste()
            }
        case "ctx.rename":
            dismissContext()
            let targets = targets(for: entry)
            if targets.count > 1 { startBulkRename(targets) } else { startRename(entry) }
        case "ctx.trash":
            dismissContext()
            moveToTrash(targets(for: entry).map(\.path))
        case "ctx.delete":
            dismissContext()
            askToErase(targets(for: entry))
        case "ctx.restore":
            dismissContext()
            restore(targets(for: entry))
        case "ctx.extract-here":
            dismissContext()
            extractHere(targets(for: entry))
        case "ctx.compress":
            startCompress(targets(for: entry))
        default:
            dismissContext()
        }
    }

    // MARK: - Chooser

    /// Save: the name in the bar. Observed — the field is drawn from it.
    var saveName: String
    var chooserFilterIndex = 0
    /// Save over something already there, waiting on a yes.
    var pendingOverwrite: String?

    func setChooserFilter(_ index: Int) {
        guard let chooser, chooser.filters.indices.contains(index) else { return }
        chooserFilterIndex = index
        chooserFilter.current = chooser.filters[index]
        let source = self.source
        layout.updateAllTabs { $0.reload(from: source) }
        ViewInvalidation.markDirty()
    }

    /// What Open would answer with right now; nil greys the button.
    var openAnswer: [String]? {
        chooser?.openAnswer(selected: selectedEntries)
    }

    /// What Choose would answer with right now, in folder mode.
    var folderAnswer: String? {
        chooser?.folderAnswer(selected: selectedEntries, showing: listing.path)
    }

    /// Open or Save. Open on a folder goes into it; Save over a file asks.
    func confirmChoice() {
        guard let chooser else { return }
        // The app that asked opens a path; a server's address is not one.
        // Browsing a server in a picker is still allowed — to look, or to
        // download into a local folder and pick that.
        if isOnServer, selectedEntries.contains(where: { !$0.isDirectory }) || chooser.mode == .save {
            notice = "Pick a file on this computer — download it first to use one from a server"
            ViewInvalidation.markDirty()
            return
        }
        switch chooser.mode {
        case .open, .openMultiple:
            if let answer = chooser.openAnswer(selected: selectedEntries) {
                finishChoosing(answer)
            } else if let folder = selectedEntries.first(where: \.isDirectory) {
                go(folder.path)
            }
        case .folder:
            if let answer = folderAnswer { finishChoosing([answer]) }
        case .save:
            do {
                let target = try chooser.saveTarget(name: saveName, in: listing.path)
                if TrashCan.isDirectory(target) {
                    go(target)
                    saveName = chooser.suggestedName ?? ""
                } else if source.exists(target) {
                    pendingOverwrite = target
                } else {
                    finishChoosing([target])
                }
            } catch {
                notice = (error as? FileAccessError)?.message ?? error.localizedDescription
            }
        }
        ViewInvalidation.markDirty()
    }

    func resolveOverwrite(_ replace: Bool) {
        guard let target = pendingOverwrite else { return }
        pendingOverwrite = nil
        if replace { finishChoosing([target]) }
        ViewInvalidation.markDirty()
    }

    /// Cancel, Escape and closing the window all come here — as does
    /// closing the last tab. No answer is the answer.
    func cancelChoosing() {
        exit(1)
    }

    private func finishChoosing(_ paths: [String]) {
        do {
            try chooser?.deliver(paths)
        } catch {
            notice = "Could not hand the choice back: \(error.localizedDescription)"
            ViewInvalidation.markDirty()
            return
        }
        // The caller is blocked on this process; leaving is the reply.
        exit(0)
    }

    // MARK: - New folder

    /// A folder being named, in a row at the top of one pane's list. Nothing
    /// is made until Enter: a folder that exists while it is still being
    /// named has to be renamed once it is, and Escape would have to delete it.
    struct NewFolderDraft: Equatable {
        var paneID: Int
        var tabID: Int
        var directory: String
        var name: String
    }

    var newFolderDraft: NewFolderDraft?

    func startNewFolder() {
        dismissContext()
        cancelRename()
        let tab = tabSet.current
        guard !TrashPath.isTrash(tab.listing.path) else {
            notice = "Folders cannot be made in the Trash"
            ViewInvalidation.markDirty()
            return
        }
        guard tab.listing.error == nil else { return }
        let directory = tab.listing.path
        let source = self.source
        // The field focuses itself only when nothing else has the keyboard,
        // and the address bar may.
        FocusManager.clear()
        // A server is asked nothing: its folder's names are the listing on
        // screen. (`source.exists` says yes to every remote address.)
        let taken = Set(tab.listing.entries.map(\.name))
        let exists: (String) -> Bool = RemoteURL.isRemote(directory)
            ? { taken.contains(($0 as NSString).lastPathComponent) }
            : { source.exists($0) }
        newFolderDraft = NewFolderDraft(
            paneID: layout.activePaneID, tabID: tab.id, directory: directory,
            name: NewFolder.freeName(in: directory, exists: exists)
        )
        notice = nil
        ViewInvalidation.markDirty()
    }

    var newFolderName: Binding<String> {
        Binding(
            get: { [unowned self] in newFolderDraft?.name ?? "" },
            set: { [unowned self] in newFolderDraft?.name = $0 }
        )
    }

    func commitNewFolder() {
        guard let draft = newFolderDraft else { return }
        if RemoteURL.isRemote(draft.directory) {
            commitRemoteNewFolder(draft)
            return
        }
        do {
            let path = try NewFolder.make(named: draft.name, in: draft.directory)
            newFolderDraft = nil
            FocusManager.clear()
            reloadAfterChange(in: [draft.directory])
            undoHistory.record(.created([path]))
            // Selected where it landed in the sort, and scrolled to.
            if layout.tab(id: draft.tabID)?.listing.path == draft.directory,
               let paneID = layout.paneID(containingTab: draft.tabID)
            {
                layout.updatePane(id: paneID) { pane in
                    pane.tabs.updateTab(id: draft.tabID) { $0.selected = path }
                }
                if let index = layout.tab(id: draft.tabID)?.listing.entries
                    .firstIndex(where: { $0.path == path })
                {
                    let row = FileListMetrics.rowHeight
                    scrollPosition(for: draft.tabID).scroll(to: max(0, Float(index - 3) * row))
                }
            }
            notice = "Created \u{201C}\((path as NSString).lastPathComponent)\u{201D}"
        } catch {
            // The row stays, with what was typed, to be fixed and tried again.
            notice = (error as? FileAccessError)?.message ?? error.localizedDescription
        }
        ViewInvalidation.markDirty()
    }

    func cancelNewFolder() {
        guard newFolderDraft != nil else { return }
        newFolderDraft = nil
        FocusManager.clear()
        ViewInvalidation.markDirty()
    }

    // MARK: - Rename

    /// A row whose name is being edited in place.
    struct RenameDraft: Equatable {
        var tabID: Int
        var path: String
        var name: String
    }

    var renameDraft: RenameDraft?

    /// F2 or Rename: the lead row, or `entry` when a menu names one.
    func startRename(_ entry: FileEntry? = nil) {
        dismissContext()
        // F2 on a selection of many is the bulk rename, as in Dolphin.
        if entry == nil, selectedEntries.count > 1 {
            startBulkRename()
            return
        }
        guard let entry = entry ?? selectedEntry else { return }
        guard !inTrash else {
            notice = "Restore it first to rename it"
            ViewInvalidation.markDirty()
            return
        }
        cancelNewFolder()
        FocusManager.clear()
        tabSet.updateCurrent { $0.selected = entry.path }
        renameDraft = RenameDraft(tabID: tabSet.currentID, path: entry.path, name: entry.name)
        notice = nil
        ViewInvalidation.markDirty()
    }

    var renameName: Binding<String> {
        Binding(
            get: { [unowned self] in renameDraft?.name ?? "" },
            set: { [unowned self] in renameDraft?.name = $0 }
        )
    }

    func commitRename() {
        guard let draft = renameDraft else { return }
        if RemoteURL.isRemote(draft.path) {
            commitRemoteRename(draft)
            return
        }
        do {
            let path = try Rename.rename(draft.path, to: draft.name)
            renameDraft = nil
            FocusManager.clear()
            guard path != draft.path else {
                ViewInvalidation.markDirty()
                return
            }
            let folder = (path as NSString).deletingLastPathComponent
            // A tab open inside a renamed folder follows it.
            layout.rebaseTabs(from: draft.path, to: path, source: source)
            rebaseRememberedViews(from: draft.path, to: path)
            reloadAfterChange(in: [folder])
            undoHistory.record(.renamed(from: draft.path, to: path))
            // It moves to wherever its new name sorts, and stays selected.
            if let paneID = layout.paneID(containingTab: draft.tabID) {
                layout.updatePane(id: paneID) { pane in
                    pane.tabs.updateTab(id: draft.tabID) { $0.selected = path }
                }
            }
            if let index = layout.tab(id: draft.tabID)?.listing.entries
                .firstIndex(where: { $0.path == path })
            {
                let row = FileListMetrics.rowHeight
                scrollPosition(for: draft.tabID).scroll(to: max(0, Float(index - 3) * row))
            }
            notice = "Renamed to \u{201C}\((path as NSString).lastPathComponent)\u{201D}"
        } catch {
            // The field stays open with what was typed, to be fixed.
            notice = (error as? FileAccessError)?.message ?? error.localizedDescription
        }
        ViewInvalidation.markDirty()
    }

    func cancelRename() {
        guard renameDraft != nil else { return }
        renameDraft = nil
        FocusManager.clear()
        ViewInvalidation.markDirty()
    }

    // MARK: - Terminal

    /// A terminal whose shell starts in `folder`, or in the folder this tab
    /// shows. Which terminal is `TerminalChoice`'s question.
    func openTerminal(in folder: String? = nil) {
        dismissContext()
        let folder = folder ?? listing.path
        if refuseOnServer(folder, "A terminal") { return }
        guard !TrashPath.isTrash(folder) else {
            notice = "The Trash is not a folder a terminal can open in"
            ViewInvalidation.markDirty()
            return
        }
        notice = TerminalChoice.open(in: folder)
            ? nil
            : "No terminal to open — install one, or set $TERMINAL"
        ViewInvalidation.markDirty()
    }

    // MARK: - Bulk rename

    /// Many names at once, edited as text: line n is item n. The pane shows
    /// this instead of its list while it is open — see `BulkRenamePane`.
    struct BulkRenameDraft {
        var tabID: Int
        var directory: String
        /// The items, in the order the list showed them when this opened.
        var names: [String]
        var isDirectory: [Bool]
        var text: String
        /// Recomputed on every change to `text`, against the disk.
        var plan: BulkRename.Plan
        var find = ""
        var replacement = ""
        var regex = false
        var template = "{name} {n:2}"
        var keepExtensions = true
        /// What the last transform could not do — a broken regex, a template
        /// with a field nobody knows.
        var transformError: String?
    }

    var bulkRenameDraft: BulkRenameDraft?
    /// The editor's share of the pane, against the list of changes beside it.
    var bulkRenameFraction: Float = 0.5
    @ObservationIgnored let bulkRenameEditor = EditorController()

    /// The selection when there is more than one, and otherwise everything
    /// in the folder — in the order the list shows them, which is the order
    /// the buffer is in.
    func startBulkRename(_ entries: [FileEntry]? = nil) {
        dismissContext()
        let selection = selectedEntries
        let entries = entries ?? (selection.count > 1 ? selection : listing.entries)
        guard !entries.isEmpty else {
            notice = "Nothing here to rename"
            ViewInvalidation.markDirty()
            return
        }
        if let entry = entries.first(where: { RemoteURL.isRemote($0.path) }),
           refuseOnServer(entry.path, "Renaming many at once")
        {
            return
        }
        guard !inTrash else {
            notice = "Restore them first to rename them"
            ViewInvalidation.markDirty()
            return
        }
        cancelNewFolder()
        cancelRename()
        FocusManager.clear()
        let directory = (entries[0].path as NSString).deletingLastPathComponent
        let names = entries.map(\.name)
        let text = BulkRename.text(of: names)
        bulkRenameDraft = BulkRenameDraft(
            tabID: tabSet.currentID, directory: directory, names: names,
            isDirectory: entries.map(\.isDirectory), text: text,
            plan: BulkRename.plan(directory: directory, names: names, text: text)
        )
        notice = nil
        ViewInvalidation.markDirty()
    }

    var bulkRenameText: Binding<String> {
        Binding(
            get: { [unowned self] in bulkRenameDraft?.text ?? "" },
            set: { [unowned self] text in
                guard var draft = bulkRenameDraft, draft.text != text else { return }
                draft.text = text
                draft.plan = BulkRename.plan(directory: draft.directory, names: draft.names, text: text)
                bulkRenameDraft = draft
            }
        )
    }

    /// A binding into the draft's toolbar fields.
    func bulkRenameField<Value>(_ key: WritableKeyPath<BulkRenameDraft, Value>, empty: Value) -> Binding<Value> {
        Binding(
            get: { [unowned self] in bulkRenameDraft?[keyPath: key] ?? empty },
            set: { [unowned self] in
                bulkRenameDraft?[keyPath: key] = $0
                ViewInvalidation.markDirty()
            }
        )
    }

    func applyBulkTransform(_ transform: RenameTransform) {
        guard var draft = bulkRenameDraft else { return }
        do {
            let lines = try transform.apply(
                to: BulkRename.lines(of: draft.text),
                keepExtensions: draft.keepExtensions, isDirectory: draft.isDirectory
            )
            draft.transformError = nil
            bulkRenameDraft = draft
            bulkRenameText.wrappedValue = lines.joined(separator: "\n")
        } catch let invalid as RenameTransform.Invalid {
            bulkRenameDraft?.transformError = invalid.message
        } catch {
            bulkRenameDraft?.transformError = error.localizedDescription
        }
        ViewInvalidation.markDirty()
    }

    func replaceInBulkRename() {
        guard let draft = bulkRenameDraft else { return }
        applyBulkTransform(.replace(
            find: draft.find, with: draft.replacement, regex: draft.regex, ignoreCase: false
        ))
    }

    func numberBulkRename() {
        guard let draft = bulkRenameDraft else { return }
        applyBulkTransform(.number(template: draft.template))
    }

    /// Back to the names as they are on disk.
    func resetBulkRename() {
        guard let draft = bulkRenameDraft else { return }
        bulkRenameDraft?.transformError = nil
        bulkRenameText.wrappedValue = BulkRename.text(of: draft.names)
        ViewInvalidation.markDirty()
    }

    func commitBulkRename() {
        guard let draft = bulkRenameDraft else { return }
        // Planned again: the folder may have changed since the last keystroke.
        let plan = BulkRename.plan(directory: draft.directory, names: draft.names, text: draft.text)
        bulkRenameDraft?.plan = plan
        guard plan.canApply else {
            notice = plan.moves.isEmpty && plan.problem == nil
                ? "No name has changed"
                : "Fix the marked lines first"
            ViewInvalidation.markDirty()
            return
        }
        do {
            let moves = try BulkRename.apply(plan.moves)
            let change = FileChange.renamedAll(moves)
            bulkRenameDraft = nil
            FocusManager.clear()
            for step in change.relocations {
                layout.rebaseTabs(from: step.from, to: step.to, source: source)
                rebaseRememberedViews(from: step.from, to: step.to)
            }
            reloadAfterChange(in: [draft.directory])
            undoHistory.record(change)
            // What was renamed stays selected, under its new names.
            if let paneID = layout.paneID(containingTab: draft.tabID) {
                layout.updatePane(id: paneID) { pane in
                    pane.tabs.updateTab(id: draft.tabID) { tab in
                        tab.selection.selectAll(moves.map(\.to))
                    }
                }
            }
            notice = "Renamed \(Self.items(moves.count))"
        } catch {
            // The pane stays open with the buffer as it was, to be fixed.
            notice = (error as? FileAccessError)?.message ?? error.localizedDescription
        }
        ViewInvalidation.markDirty()
    }

    func cancelBulkRename() {
        guard bulkRenameDraft != nil else { return }
        bulkRenameDraft = nil
        FocusManager.clear()
        ViewInvalidation.markDirty()
    }

    // MARK: - Undo

    /// Trash, restore and copy, each reversible through the Trash — see
    /// `FileChange`. Not observed: nothing is drawn from it.
    @ObservationIgnored private(set) var undoHistory = FileUndoHistory()

    func undo() { step(redo: false) }
    func redo() { step(redo: true) }

    private func step(redo: Bool) {
        dismissContext()
        guard !copying, !erasing, !extracting, !compressing else {
            notice = "Wait for the copy, delete or archive to finish"
            ViewInvalidation.markDirty()
            return
        }
        let result = redo ? undoHistory.redo(using: trash) : undoHistory.undo(using: trash)
        guard let (change, reversal) = result else {
            notice = redo ? "Nothing to redo" : "Nothing to undo"
            ViewInvalidation.markDirty()
            return
        }
        reloadAfterChange(in: reversal.folders)
        // The inverse describes what was just done, so its relocations are
        // where things went now.
        for move in reversal.inverse?.relocations ?? [] {
            layout.rebaseTabs(from: move.from, to: move.to, source: source)
            rebaseRememberedViews(from: move.from, to: move.to)
        }
        let done = reversal.inverse?.count ?? 0
        var text = (redo ? "Redo: " : "Undo: ") + Self.describeReversal(of: change, count: done)
        if let failure = reversal.failures.first {
            let name = (failure.path as NSString).lastPathComponent
            text += done > 0 ? "; " : ""
            text += "\u{201C}\(name)\u{201D}: \(failure.message)"
        }
        notice = text
        ViewInvalidation.markDirty()
    }

    private static func describeReversal(of change: FileChange, count: Int) -> String {
        switch change {
        case .trashed: "put back \(items(count)) from the Trash"
        case .restored: "moved \(items(count)) back to the Trash"
        case .copied: count == 1 ? "moved the copy to the Trash" : "moved \(count) copies to the Trash"
        case .created: count == 1 ? "moved the new folder to the Trash" : "moved \(count) new folders to the Trash"
        case .extracted: count == 1 ? "moved what was extracted to the Trash" : "moved \(count) extractions to the Trash"
        case .archived: count == 1 ? "moved the new archive to the Trash" : "moved \(count) new archives to the Trash"
        case .renamed(let from, _): "renamed back to \u{201C}\((from as NSString).lastPathComponent)\u{201D}"
        case .moved: "moved \(items(count)) back"
        case .renamedAll: "renamed \(items(count)) back"
        case .combined: "reversed \(items(count))"
        }
    }

    // MARK: - Trash

    var inTrash: Bool { TrashPath.isTrash(listing.path) }

    /// Delete throws the selection away; Shift+Delete, or Delete inside the
    /// Trash, asks and then removes it for good.
    func deleteSelected(permanently: Bool) {
        dismissContext()
        let entries = selectedEntries
        guard !entries.isEmpty else { return }
        // A server has no Trash: Delete is the question Shift+Delete asks.
        if permanently || inTrash || isOnServer {
            askToErase(entries)
        } else {
            moveToTrash(entries.map(\.path))
        }
    }

    /// A rename per file, so it runs here rather than on a worker: it is done
    /// before the next frame whatever the size of what is thrown away.
    func moveToTrash(_ paths: [String]) {
        guard !paths.isEmpty else { return }
        if paths.contains(where: RemoteURL.isRemote) {
            let remoteRows = listing.entries.filter { paths.contains($0.path) }
            askToErase(remoteRows)
            return
        }
        var moved: [TrashItem] = []
        var failures: [FileAccessError] = []
        for path in paths {
            do {
                moved.append(try trash.trash(path))
            } catch let error as FileAccessError {
                failures.append(error)
            } catch {
                failures.append(FileAccessError(path: path, message: error.localizedDescription))
            }
        }
        reloadAfterChange(in: moved.map(\.originalFolder))
        undoHistory.record(.trashed(moved))
        if let failure = failures.first {
            let name = (failure.path as NSString).lastPathComponent
            notice = "Could not move \u{201C}\(name)\u{201D} to the Trash: \(failure.message)"
                + " — Shift+Delete deletes it for good"
        } else if moved.count == 1 {
            notice = "Moved \u{201C}\(moved[0].name)\u{201D} to the Trash"
        } else {
            notice = "Moved \(Self.items(moved.count)) to the Trash"
        }
        ViewInvalidation.markDirty()
    }

    func restore(_ entries: [FileEntry]) {
        var restored: [String] = []
        var failures: [FileAccessError] = []
        for entry in entries {
            guard let item = trash.item(trashedPath: entry.path) else {
                failures.append(FileAccessError(path: entry.path, message: "Not in the Trash any more"))
                continue
            }
            do {
                restored.append(try trash.restore(item))
            } catch let error as FileAccessError {
                failures.append(error)
            } catch {
                failures.append(FileAccessError(path: entry.path, message: error.localizedDescription))
            }
        }
        let folders = restored.map { ($0 as NSString).deletingLastPathComponent }
        reloadAfterChange(in: folders)
        undoHistory.record(.restored(restored))
        if let failure = failures.first {
            notice = "Could not restore: \(failure.message)"
        } else if restored.count == 1 {
            let name = (restored[0] as NSString).lastPathComponent
            notice = "Restored \u{201C}\(name)\u{201D} to \(folders[0])"
        } else {
            notice = "Restored \(Self.items(restored.count))"
        }
        ViewInvalidation.markDirty()
    }

    /// Removing for good waits on a yes. Observed: the bar is drawn from it.
    struct PendingErase {
        enum What {
            /// Files outside the Trash — Shift+Delete.
            case files([String])
            /// Things in the Trash, by their path in `files/`.
            case trashed([String])
            case everything
            /// Rows on a server, which has no Trash to throw them into.
            case remote([FileEntry])
        }

        var what: What
        var message: String
    }

    var pendingErase: PendingErase?
    @ObservationIgnored private var erasing = false

    func askToErase(_ entries: [FileEntry]) {
        guard !entries.isEmpty, !erasing else { return }
        let named = entries.count == 1
            ? "\u{201C}\(entries[0].name)\u{201D}" : Self.items(entries.count)
        if let server = entries.compactMap({ RemoteURL($0.path)?.server }).first {
            pendingErase = PendingErase(
                what: .remote(entries),
                message: "Delete \(named) from \(server.host) for good? A server has no Trash."
            )
            ViewInvalidation.markDirty()
            return
        }
        let paths = entries.map(\.path)
        let inTrash = entries.allSatisfy { trash.item(trashedPath: $0.path) != nil }
        pendingErase = PendingErase(
            what: inTrash ? .trashed(paths) : .files(paths),
            message: "Delete \(named) for good? This cannot be undone."
        )
        ViewInvalidation.markDirty()
    }

    func askToEmptyTrash() {
        dismissContext()
        guard !erasing else { return }
        let count = trash.items().count
        guard count > 0 else {
            notice = "The Trash is empty"
            ViewInvalidation.markDirty()
            return
        }
        pendingErase = PendingErase(
            what: .everything,
            message: "Delete \(Self.items(count)) in the Trash for good? This cannot be undone."
        )
        ViewInvalidation.markDirty()
    }

    /// The erase bar's answer.
    func resolveErase(_ confirmed: Bool) {
        guard let pending = pendingErase else { return }
        pendingErase = nil
        guard confirmed else {
            ViewInvalidation.markDirty()
            return
        }
        if case .remote(let entries) = pending.what {
            eraseRemote(entries)
            return
        }
        erasing = true
        notice = "Deleting…"
        ViewInvalidation.markDirty()
        let trash = self.trash
        // Off the frame loop, like a copy: removing a tree walks all of it.
        Thread.detachNewThread { [weak self] in
            let failures: [FileAccessError]
            var folders: [String] = []
            switch pending.what {
            case .files(let paths):
                failures = FileEraser.erase(paths)
                folders = paths.map { ($0 as NSString).deletingLastPathComponent }
            case .trashed(let paths):
                failures = paths.compactMap { path in
                    guard let item = trash.item(trashedPath: path) else { return nil }
                    do {
                        try trash.erase(item)
                        return nil
                    } catch {
                        return FileAccessError(path: path, message: error.localizedDescription)
                    }
                }
            case .everything:
                failures = trash.empty()
            case .remote:
                failures = []
            }
            let changed = folders
            MainQueue.async { [weak self] in
                self?.finishErase(failures, folders: changed)
            }
        }
    }

    private func finishErase(_ failures: [FileAccessError], folders: [String]) {
        erasing = false
        reloadAfterChange(in: folders)
        if let failure = failures.first {
            let name = (failure.path as NSString).lastPathComponent
            notice = "Could not delete \u{201C}\(name)\u{201D}: \(failure.message)"
        } else {
            notice = "Deleted"
        }
        ViewInvalidation.markDirty()
    }

    /// Every tab on any of `folders`, and every tab on the Trash, which
    /// changes whenever anything goes in or comes out.
    func reloadAfterChange(in folders: [String]) {
        let source = self.source
        for folder in Set(folders + [TrashPath.uri]) {
            layout.updateTabs(showing: FolderHistory.normalize(folder)) { $0.reload(from: source) }
        }
    }

    // MARK: - Archives

    /// The Cancel in the status line, while an extraction or a compression is
    /// running. Observed: the button is drawn from it.
    private(set) var archiveWorkRunning = false
    /// Read by the worker's progress callback, written from the frame loop.
    @ObservationIgnored private var archiveCancel = CancelFlag()

    /// Stops the extraction or compression that is running, at its next
    /// block. Nothing half-done is left: an extraction's staging folder and a
    /// compression's hidden file are both removed by the step that notices.
    func cancelArchiveWork() {
        guard archiveWorkRunning else { return }
        archiveCancel.cancel()
        notice = "Cancelling…"
        ViewInvalidation.markDirty()
    }

    /// Starts a new piece of archive work with a flag of its own, so a Cancel
    /// that lands as one finishes cannot stop the next.
    private func beginArchiveWork() -> CancelFlag {
        archiveCancel = CancelFlag()
        archiveWorkRunning = true
        return archiveCancel
    }

    /// An extraction is running on its worker. A second waits rather than
    /// queueing: two at once would only fight over the disk.
    @ObservationIgnored private var extracting = false

    /// A locked zip, waiting on its password. Observed: the bar is drawn
    /// from it.
    struct PasswordRequest {
        var archive: FileEntry
        /// The last password tried did not open it.
        var wrong: Bool
        var password = ""
    }

    var passwordRequest: PasswordRequest?
    /// Locked archives still to ask about, after the one being asked about:
    /// a selection of several is asked about one at a time. Each carries
    /// whether its last try was wrong.
    @ObservationIgnored private var passwordQueue: [(FileEntry, Bool)] = []

    /// Extract Here, for every archive among `entries` — each beside itself,
    /// by `ArchiveUnpacker`'s rule. Anything that is not an archive by name
    /// is passed over; a selection of three zips and a text file means the
    /// three zips. A locked one is asked about afterwards.
    func extractHere(_ entries: [FileEntry]) {
        if let entry = entries.first(where: { RemoteURL.isRemote($0.path) }),
           refuseOnServer(entry.path, "Extracting")
        {
            return
        }
        let archives = entries.filter(ArchiveUnpacker.looksLikeArchive)
        guard !archives.isEmpty else { return }
        guard !extracting, passwordRequest == nil else {
            notice = "Still extracting — try again when it is done"
            ViewInvalidation.markDirty()
            return
        }
        runExtraction(archives.map { ($0, nil) })
    }

    var passwordBinding: Binding<String> {
        Binding(
            get: { [unowned self] in passwordRequest?.password ?? "" },
            set: { [unowned self] in passwordRequest?.password = $0 }
        )
    }

    /// Extract with what was typed. Nothing typed is not an attempt.
    func submitPassword() {
        guard let request = passwordRequest, !request.password.isEmpty else { return }
        passwordRequest = nil
        FocusManager.clear()
        runExtraction([(request.archive, request.password)])
    }

    /// Leave this one locked, and ask about the next.
    func cancelPassword() {
        guard let request = passwordRequest else { return }
        passwordRequest = nil
        FocusManager.clear()
        notice = "Left \u{201C}\(request.archive.name)\u{201D} unextracted"
        askNextPassword()
        ViewInvalidation.markDirty()
    }

    private func askNextPassword() {
        guard passwordRequest == nil, !passwordQueue.isEmpty else { return }
        let (archive, wrong) = passwordQueue.removeFirst()
        passwordRequest = PasswordRequest(archive: archive, wrong: wrong)
        ViewInvalidation.markDirty()
    }

    private func runExtraction(_ jobs: [(FileEntry, String?)]) {
        extracting = true
        let cancel = beginArchiveWork()
        let what = jobs.count == 1
            ? "\u{201C}\(jobs[0].0.name)\u{201D}" : Self.items(jobs.count)
        notice = "Extracting \(what)…"
        ViewInvalidation.markDirty()
        Thread.detachNewThread { [weak self] in
            var results: [(FileEntry, Result<ArchiveUnpacker.Outcome, any Error>)] = []
            for (index, (archive, password)) in jobs.enumerated() {
                // The rest of a selection goes with a Cancel, not only the
                // archive it landed in.
                if cancel.isCancelled { break }
                let folder = (archive.path as NSString).deletingLastPathComponent
                let step = jobs.count > 1 ? " (\(index + 1) of \(jobs.count))" : ""
                // One notice per percent, not one per block: a block is 64 KiB
                // and a frame per block would be the window's whole budget.
                var shown = -1
                let result = Result {
                    try ArchiveUnpacker.extractHere(
                        archive.path, into: folder, password: password
                    ) { progress in
                        let percent = Int(progress.fraction * 100)
                        if percent != shown {
                            shown = percent
                            let text = "Extracting \u{201C}\(archive.name)\u{201D}\(step)… \(percent)%"
                            MainQueue.async { [weak self] in self?.showProgress(text) }
                        }
                        return !cancel.isCancelled
                    }
                }
                results.append((archive, result))
            }
            let finished = results
            let cancelled = cancel.isCancelled
            MainQueue.async { [weak self] in
                self?.finishExtract(finished, cancelled: cancelled)
            }
        }
    }

    private func showProgress(_ text: String) {
        // A late percentage must not paint over the result, or over
        // "Cancelling…".
        guard extracting, !archiveCancel.isCancelled else { return }
        notice = text
        ViewInvalidation.markDirty()
    }

    private func finishExtract(
        _ results: [(FileEntry, Result<ArchiveUnpacker.Outcome, any Error>)],
        cancelled: Bool
    ) {
        extracting = false
        archiveWorkRunning = false
        var made: [String] = []
        var problems: [String] = []
        var locked: [(FileEntry, Bool)] = []
        for (archive, result) in results {
            switch result {
            case .success(let outcome):
                if outcome.extraction.cancelled { continue }
                if outcome.extraction.needsPassword || outcome.extraction.wrongPassword {
                    locked.append((archive, outcome.extraction.wrongPassword))
                    continue
                }
                if let path = outcome.result { made.append(path) }
                let failures = outcome.extraction.failures
                if let failure = failures.first {
                    let more = failures.count > 1 ? " (and \(failures.count - 1) more)" : ""
                    let name = (failure.path as NSString).lastPathComponent
                    problems.append("\(name): \(failure.message)\(more)")
                } else if outcome.result == nil {
                    problems.append("\(archive.name) is empty")
                }
            case .failure(let error):
                let message = (error as? ArchiveError)?.message
                    ?? (error as? FileAccessError)?.message
                    ?? error.localizedDescription
                problems.append("\(archive.name): \(message)")
            }
        }
        if !made.isEmpty { undoHistory.record(.extracted(made)) }
        reloadAfterChange(in: results.map { ($0.0.path as NSString).deletingLastPathComponent })
        // The result selected, if the folder it went into is still the one
        // on screen — the user may have gone elsewhere while it ran.
        if let last = made.last,
           FolderHistory.normalize(listing.path)
               == FolderHistory.normalize((last as NSString).deletingLastPathComponent)
        {
            tabSet.updateCurrent { $0.selected = last }
        }
        if cancelled {
            // What finished before the Cancel stays, and says so; the one it
            // landed in left nothing, and nothing after it was started.
            notice = made.isEmpty
                ? "Cancelled — nothing was extracted"
                : "Cancelled after extracting \(made.count == 1 ? "1 archive" : "\(made.count) archives")"
            passwordQueue.removeAll()
            ViewInvalidation.markDirty()
            return
        }
        if made.isEmpty, problems.isEmpty, !locked.isEmpty {
            // The bar is the whole message.
            notice = nil
        } else {
            var text: String
            switch made.count {
            case 0: text = "Nothing was extracted"
            case 1: text = "Extracted to \u{201C}\((made[0] as NSString).lastPathComponent)\u{201D}"
            default: text = "Extracted \(made.count) archives"
            }
            if let problem = problems.first { text += "; " + problem }
            notice = text
        }
        // A wrong try is asked again before anything still waiting.
        passwordQueue.insert(contentsOf: locked, at: 0)
        askNextPassword()
        ViewInvalidation.markDirty()
    }

    // MARK: - Compress

    /// Compress…, waiting on a name and a format. Observed: the bar is drawn
    /// from it.
    struct CompressDraft {
        var sources: [String]
        var directory: String
        var name: String
        var format: ArchiveFormat
        /// Zip only; the field is not shown for anything else, and what was
        /// typed is dropped if the format changes away from zip.
        var password = ""
    }

    var compressDraft: CompressDraft?
    /// The format picked last time, offered first next time.
    @ObservationIgnored private var lastCompressFormat: ArchiveFormat = .zip
    @ObservationIgnored private var compressing = false

    /// Opens the Compress bar for `entries`, which become one archive in the
    /// folder they are in.
    func startCompress(_ entries: [FileEntry]) {
        if let entry = entries.first(where: { RemoteURL.isRemote($0.path) }),
           refuseOnServer(entry.path, "Compressing")
        {
            return
        }
        dismissContext()
        guard !entries.isEmpty else { return }
        guard !inTrash else {
            notice = "Restore it first — nothing is compressed out of the Trash"
            ViewInvalidation.markDirty()
            return
        }
        let paths = entries.map(\.path)
        compressDraft = CompressDraft(
            sources: paths,
            directory: (paths[0] as NSString).deletingLastPathComponent,
            name: ArchivePacker.suggestedName(for: paths),
            format: lastCompressFormat
        )
        ViewInvalidation.markDirty()
    }

    func cancelCompress() {
        compressDraft = nil
        FocusManager.clear()
        ViewInvalidation.markDirty()
    }

    var compressName: Binding<String> {
        Binding(
            get: { [unowned self] in compressDraft?.name ?? "" },
            set: { [unowned self] in compressDraft?.name = $0 }
        )
    }

    var compressPassword: Binding<String> {
        Binding(
            get: { [unowned self] in compressDraft?.password ?? "" },
            set: { [unowned self] in compressDraft?.password = $0 }
        )
    }

    var compressFormat: Binding<ArchiveFormat> {
        Binding(
            get: { [unowned self] in compressDraft?.format ?? lastCompressFormat },
            set: { [unowned self] format in
                compressDraft?.format = format
                if !format.supportsPassword { compressDraft?.password = "" }
                ViewInvalidation.markDirty()
            }
        )
    }

    func confirmCompress() {
        guard let draft = compressDraft else { return }
        guard ArchivePacker.isUsableName(draft.name) else {
            notice = "An archive needs a name, without a slash in it"
            ViewInvalidation.markDirty()
            return
        }
        guard !compressing else {
            notice = "Still compressing — try again when it is done"
            ViewInvalidation.markDirty()
            return
        }
        compressDraft = nil
        FocusManager.clear()
        lastCompressFormat = draft.format
        compressing = true
        let cancel = beginArchiveWork()
        let target = ArchivePacker.destination(
            named: draft.name, format: draft.format, in: draft.directory
        )
        let name = (target as NSString).lastPathComponent
        let password = draft.format.supportsPassword && !draft.password.isEmpty
            ? draft.password : nil
        notice = "Compressing \u{201C}\(name)\u{201D}…"
        ViewInvalidation.markDirty()
        Thread.detachNewThread { [weak self] in
            var shown = -1
            let result = Result {
                try Archive.create(
                    target, format: draft.format, from: draft.sources, password: password
                ) { progress in
                    let percent = Int(progress.fraction * 100)
                    if percent != shown {
                        shown = percent
                        let text = "Compressing \u{201C}\(name)\u{201D}… \(percent)%"
                        MainQueue.async { [weak self] in self?.showCompressProgress(text) }
                    }
                    return !cancel.isCancelled
                }
            }
            MainQueue.async { [weak self] in
                self?.finishCompress(result, target: target, count: draft.sources.count)
            }
        }
    }

    private func showCompressProgress(_ text: String) {
        guard compressing, !archiveCancel.isCancelled else { return }
        notice = text
        ViewInvalidation.markDirty()
    }

    private func finishCompress(
        _ result: Result<CreateOutcome, any Error>, target: String, count: Int
    ) {
        compressing = false
        archiveWorkRunning = false
        let directory = (target as NSString).deletingLastPathComponent
        let name = (target as NSString).lastPathComponent
        switch result {
        case .success(let outcome) where outcome.cancelled:
            notice = "Cancelled — \u{201C}\(name)\u{201D} was not made"
        case .success(let outcome):
            undoHistory.record(.archived([target]))
            reloadAfterChange(in: [directory])
            if FolderHistory.normalize(listing.path) == FolderHistory.normalize(directory) {
                tabSet.updateCurrent { $0.selected = target }
            }
            var text = "Compressed \(Self.items(count)) to \u{201C}\(name)\u{201D}"
            if let failure = outcome.failures.first {
                let more = outcome.failures.count > 1
                    ? " (and \(outcome.failures.count - 1) more)" : ""
                text += "; left out \((failure.path as NSString).lastPathComponent): "
                    + "\(failure.message)\(more)"
            }
            notice = text
        case .failure(let error):
            let message = (error as? ArchiveError)?.message ?? error.localizedDescription
            notice = "Could not compress to \u{201C}\(name)\u{201D}: \(message)"
        }
        ViewInvalidation.markDirty()
    }

    // MARK: - Servers

    // What the window shows about servers. The behaviour is in
    // RemoteSession.swift; stored properties cannot live in an extension.

    /// A server that wants a password, asked in a bar. Observed.
    var remoteLogin: RemoteLoginRequest?
    /// Connect to Server…: the address being typed. Observed.
    var connectDraft: String?
    /// The sidebar's servers, most recently used first. Observed.
    var servers: [RemoteURL] { didSet { saveProfile() } }
    /// A transfer is running; the status line's Cancel stops it. Observed.
    var transferRunning = false
    @ObservationIgnored var transferCancel = CancelFlag()
    /// A transfer some of whose names are already taken, waiting on the
    /// clash bar. Observed.
    var pendingTransfer: RemoteTransferPlan?
    /// Rows from a server being dragged inside the window, and the pane they
    /// would be let go of on. Observed: the pane lights up from it.
    var remoteDrag: RemoteDrag?
    /// A row to select once a server folder's new listing arrives — the
    /// folder just made, the name just given. Selecting it at once would not
    /// stick: the listing on screen is still the old one, without it.
    @ObservationIgnored var selectAfterFetch: [String: (tabID: Int, path: String)] = [:]

    // MARK: - Copying

    /// A drop some of whose names are already taken, waiting on one answer
    /// for all of them. See `ClashChoice` for why one.
    struct PendingCopy {
        var plan: CopyPlan
        var folderTitle: String
    }

    /// Up while the clash bar is showing. Observed: the bar is drawn from it.
    var pendingCopy: PendingCopy?
    /// A copy is running on its worker. A second drop waits rather than
    /// racing the first for the same names.
    @ObservationIgnored private var copying = false

    /// What a drag carrying files is aimed at, for the view to light up.
    /// Observed, and written only as the target changes.
    enum DropHover: Equatable {
        case folder(paneID: Int, path: String)
        case pane(Int)
        case tab(Int)
        case place(String)
    }

    var dropHover: DropHover?

    func setDropHover(_ target: DropHover, _ on: Bool) {
        if on {
            if dropHover != target { dropHover = target }
        } else if dropHover == target {
            dropHover = nil
        }
    }

    // Every drop that lands somewhere in a pane goes into a folder; these only
    // say which folder. Moved when it is on the same filesystem as that
    // folder and copied when it is not, which is Explorer's rule — and onto
    // the Trash, thrown away.

    /// Into that tab's folder — whichever pane the tab is in.
    func dropOnTab(id: Int, _ urls: [URL]) {
        guard let tab = layout.tab(id: id) else { return }
        copyDropped(urls, into: tab.listing.path, title: tab.title)
    }

    /// Into the folder a pane is showing: a drop on its list, not on a folder
    /// in it.
    func dropInPane(_ paneID: Int, _ urls: [URL]) {
        guard let pane = layout.pane(id: paneID) else { return }
        let tab = pane.tabs.current
        copyDropped(urls, into: tab.listing.path, title: tab.title)
    }

    /// Into a folder row.
    func dropInFolder(_ entry: FileEntry, _ urls: [URL]) {
        copyDropped(urls, into: entry.path, title: entry.name)
    }

    /// Into a place in the sidebar.
    func dropOnPlace(_ place: Place, _ urls: [URL]) {
        copyDropped(urls, into: place.path, title: place.title)
    }

    private func copyDropped(_ urls: [URL], into directory: String, title: String) {
        let own = !ownDrag.isEmpty && urls.map(\.path) == ownDrag
        ownDrag = []
        dropHover = nil
        dismissContext()
        // Carried with the right button — from this window or another Lava
        // one — it asks rather than doing.
        if DropRouter.button == PointerButton.right {
            let menu = DropMenu(
                paths: urls.map(\.path), directory: directory, title: title,
                x: DropRouter.point.x, y: DropRouter.point.y
            )
            // Picked up and put back down in its own folder, from this
            // window: a drag that changed its mind, not a question.
            if !(own && menu.inPlace) { dropMenu = menu }
            ViewInvalidation.markDirty()
            return
        }
        let mode: CopyPlan.Mode = switch DropRouter.operation {
        case .copy: .copy
        case .move: .move
        case nil: .byDevice
        }
        transfer(urls.map(\.path), into: directory, title: title, mode: mode, own: own)
    }

    /// Copies or moves local `paths` into `directory`: a drop, a paste, a
    /// choice from the right-drag menu. `own` is a drag of this window's rows,
    /// let go of where it was picked up — see `ownDrag`.
    func transfer(
        _ paths: [String], into directory: String, title: String,
        mode: CopyPlan.Mode, own: Bool = false, onDone: (() -> Void)? = nil
    ) {
        // Dropped on the Trash is thrown away, not copied into it.
        if TrashPath.isTrash(directory) {
            moveToTrash(paths)
            return
        }
        // Dropped on a server's folder is sent there.
        if let folder = RemoteURL(directory) {
            upload(paths, into: folder)
            return
        }
        guard !copying, pendingCopy == nil else {
            notice = "Still copying — try again when it is done"
            ViewInvalidation.markDirty()
            return
        }
        // A copy asked for by name (Paste, Copy Here) into the folder it is
        // in is a duplicate; a plain drop there is a drag that changed its mind.
        let plan = CopyPlan.make(
            sources: paths, into: directory, source: source, mode: mode,
            duplicateInPlace: mode == .copy
        )
        guard !plan.items.isEmpty else {
            // A row picked up and let go of in the folder it came from is a
            // drag that changed its mind, not something to report.
            let changedItsMind = own && plan.refused.allSatisfy {
                if case .alreadyThere = $0 { return true }
                return false
            }
            if !changedItsMind {
                notice = Self.refusalNotice(plan, folder: title)
            }
            ViewInvalidation.markDirty()
            return
        }
        afterCopy = onDone
        if plan.clashes.isEmpty {
            startCopy(plan, choice: .skip, folderTitle: title)
        } else {
            pendingCopy = PendingCopy(plan: plan, folderTitle: title)
            ViewInvalidation.markDirty()
        }
    }

    /// Run once the copy `transfer` started has finished — a Cut whose
    /// clipboard is spent by its Paste. Dropped with a cancelled clash bar.
    @ObservationIgnored private var afterCopy: (() -> Void)?

    /// The clash bar's answer. Nil is Cancel: nothing is copied, not even the
    /// items that did not clash — the drop was one decision.
    func resolveCopy(_ choice: ClashChoice?) {
        guard let pending = pendingCopy else { return }
        pendingCopy = nil
        guard let choice else {
            afterCopy = nil
            ViewInvalidation.markDirty()
            return
        }
        startCopy(pending.plan, choice: choice, folderTitle: pending.folderTitle)
    }

    private func startCopy(_ plan: CopyPlan, choice: ClashChoice, folderTitle: String) {
        copying = true
        let verb = plan.moveCount == plan.items.count ? "Moving" : "Copying"
        notice = "\(verb) \(Self.items(plan.items.count)) to \(folderTitle)…"
        ViewInvalidation.markDirty()
        // Off the frame loop: a folder of photos takes as long as the disk
        // takes, and the window has to keep answering while it does.
        Thread.detachNewThread { [weak self] in
            let outcome = FileCopier.run(plan, clashes: choice)
            MainQueue.async { [weak self] in
                self?.finishCopy(outcome, plan: plan, folderTitle: folderTitle)
            }
        }
    }

    private func finishCopy(_ outcome: CopyOutcome, plan: CopyPlan, folderTitle: String) {
        copying = false
        let done = afterCopy
        afterCopy = nil
        done?()
        // One drop is one step to undo, however it split between moving and
        // copying.
        var changes: [FileChange] = []
        if !outcome.moves.isEmpty { changes.append(.moved(outcome.moves)) }
        if !outcome.created.isEmpty { changes.append(.copied(outcome.created)) }
        if changes.count == 1 {
            undoHistory.record(changes[0])
        } else if !changes.isEmpty {
            undoHistory.record(.combined(changes))
        }
        // A moved folder with a tab open inside it takes the tab along.
        for move in outcome.moves {
            layout.rebaseTabs(from: move.from, to: move.to, source: source)
            rebaseRememberedViews(from: move.from, to: move.to)
        }
        // Every tab on the folder dropped on — and, for a move, the folders
        // things left — in every pane: the same folder open twice should not
        // disagree about what is in it.
        let left = plan.items.filter(\.moves).map {
            ($0.source as NSString).deletingLastPathComponent
        }
        reloadAfterChange(in: [plan.directory] + left)
        notice = Self.dropNotice(outcome, folder: folderTitle)
        ViewInvalidation.markDirty()
    }

    private static func dropNotice(_ outcome: CopyOutcome, folder: String) -> String {
        var done: [String] = []
        if outcome.moved > 0 { done.append("moved \(items(outcome.moved))") }
        if outcome.copied > 0 { done.append("copied \(items(outcome.copied))") }
        var text = done.isEmpty
            ? "Nothing was dropped into \(folder)"
            : done.joined(separator: " and ") + " to \(folder)"
        text = text.prefix(1).uppercased() + text.dropFirst()
        if let failure = outcome.failures.first {
            let name = (failure.path as NSString).lastPathComponent
            let more = outcome.failures.count > 1
                ? " (and \(outcome.failures.count - 1) more)" : ""
            text += "; \(name): \(failure.message)\(more)"
        }
        return text
    }

    private static func refusalNotice(_ plan: CopyPlan, folder: String) -> String {
        switch plan.refused.first {
        case .alreadyThere?:
            return "Already in \(folder)"
        case .intoItself(let path)?:
            return "Cannot put \((path as NSString).lastPathComponent) inside itself"
        case .missing(let path)?:
            return "\((path as NSString).lastPathComponent) is not there any more"
        case nil:
            return "Nothing to copy"
        }
    }

    // MARK: - Copy, Cut and Paste

    /// What Copy or Cut last took, for Paste. Shared by every window of this
    /// process, the way a clipboard is; not the system clipboard, which holds
    /// text — Copy Path is how a path gets there.
    struct FileClipboard {
        var paths: [String]
        var cut: Bool
    }

    nonisolated(unsafe) static var clipboard: FileClipboard?

    var canPaste: Bool { Self.clipboard != nil && !isOnServer && !inTrash }

    /// Copy (or Cut) the selection — or `entries`, from a right-click.
    func copyToClipboard(_ entries: [FileEntry]? = nil, cut: Bool) {
        let chosen = entries ?? selectedEntries
        // A server's rows have no local path to copy from; the Trash's are
        // restored, not pasted somewhere.
        let paths = chosen.map(\.path).filter { $0.hasPrefix("/") }
        guard !paths.isEmpty, !inTrash else {
            notice = chosen.isEmpty ? "Nothing selected" : "These cannot be copied from here"
            ViewInvalidation.markDirty()
            return
        }
        Self.clipboard = FileClipboard(paths: paths, cut: cut)
        let what = paths.count == 1
            ? (paths[0] as NSString).lastPathComponent : Self.items(paths.count)
        notice = cut
            ? "Cut \(what) — paste to move it"
            : "Copied \(what) — paste to put a copy somewhere"
        ViewInvalidation.markDirty()
    }

    /// Into `directory`, or the folder the active pane is showing.
    func paste(into directory: String? = nil, title: String? = nil) {
        guard let clip = Self.clipboard else {
            notice = "Nothing to paste — copy or cut something first"
            ViewInvalidation.markDirty()
            return
        }
        let target = directory ?? listing.path
        guard !TrashPath.isTrash(target) else {
            notice = "Cannot paste into the Trash"
            ViewInvalidation.markDirty()
            return
        }
        let name = title ?? tabSet.current.title
        // A cut is spent by the paste that moves it: a second paste would find
        // nothing where the files were.
        transfer(
            clip.paths, into: target, title: name, mode: clip.cut ? .move : .copy,
            onDone: clip.cut ? { Self.clipboard = nil } : nil
        )
    }

    // MARK: - Dragging with the right button

    /// Rows carried with the right button: let go of over a pane, a menu asks
    /// whether to copy or move them there. Observed — the pane under the
    /// pointer lights up from it, so written only as that pane changes.
    struct RightDrag: Equatable {
        var paths: [String]
        var paneID: Int?
        /// What the first of them is, for the chip.
        var isDirectory = false
    }

    var rightDrag: RightDrag?

    /// Waiting on the answer to where a right-drag was let go of. Observed:
    /// the menu is drawn from it.
    struct DropMenu: Equatable {
        var paths: [String]
        var directory: String
        var title: String
        var x: Float
        var y: Float

        var toServer: Bool { RemoteURL.isRemote(directory) }
        var toTrash: Bool { TrashPath.isTrash(directory) }
        /// Let go of in the folder the rows are in: only a copy makes sense.
        var inPlace: Bool {
            paths.allSatisfy { ($0 as NSString).deletingLastPathComponent == directory }
        }
    }

    var dropMenu: DropMenu?

    /// A right press on a row: the menu waits for the release, as in Windows,
    /// so the press can still become a right-drag instead.
    private func rightPress(_ entry: FileEntry) {
        rightDragged = false
        dismissContext()
        // Selected on the press, as in Windows; one of several selected keeps
        // them all, since the menu or the drag is about all of them.
        if !tabSet.current.selection.contains(entry.path) {
            tabSet.updateCurrent { $0.selected = entry.path }
            ViewInvalidation.markDirty()
        }
        PointerRelease.next { [weak self] in
            guard let self, !self.rightDragged else { return }
            self.openContext(entry)
        }
    }

    @ObservationIgnored private var rightDragged = false

    func dragRight(_ entry: FileEntry, _ value: DragGestureValue) {
        switch value.phase {
        case .began:
            rightDragged = true
            dismissContext()
            dropMenu = nil
            collapseOnRelease = nil
            let selection = selectedEntries
            let entries = selection.contains(entry) ? selection : [entry]
            if !selection.contains(entry) {
                tabSet.updateCurrent { $0.selected = entry.path }
            }
            rightDrag = RightDrag(
                paths: entries.map(\.path), paneID: pane(at: value.x, value.y),
                isDirectory: entries.first?.isDirectory ?? false
            )
        case .changed:
            guard var drag = rightDrag else { return }
            let pane = pane(at: value.x, value.y)
            guard pane != drag.paneID else { return }
            drag.paneID = pane
            rightDrag = drag
        case .ended:
            guard let drag = rightDrag else { return }
            rightDrag = nil
            defer { ViewInvalidation.markDirty() }
            guard let paneID = drag.paneID, let pane = layout.pane(id: paneID) else { return }
            let tab = pane.tabs.current
            let menu = DropMenu(
                paths: drag.paths, directory: tab.listing.path,
                title: tab.title, x: value.x, y: value.y
            )
            // Picked up and put back down where it was: a drag that changed
            // its mind, not a question.
            if menu.inPlace, pane.id == layout.activePaneID { return }
            dropMenu = menu
        }
    }

    /// The right-drag menu's answer. Nil is Cancel.
    func resolveDropMenu(_ mode: CopyPlan.Mode?) {
        guard let menu = dropMenu else { return }
        dropMenu = nil
        ViewInvalidation.markDirty()
        guard let mode else { return }
        transfer(menu.paths, into: menu.directory, title: menu.title, mode: mode)
    }

    /// The pane under a point, whatever it shows.
    private func pane(at x: Float, _ y: Float) -> Int? {
        layout.panes.first { pane in
            paneFrames[pane.id].map { $0.contains(x: x, y: y) } ?? false
        }?.id
    }

    static func items(_ count: Int) -> String {
        count == 1 ? "1 item" : "\(count) items"
    }

    /// What this window last started dragging out.
    ///
    /// `.onDrop` covers the whole window, so a row let go of where it was
    /// picked up comes straight back as a drop — and a drop navigates, so a
    /// folder dragged a few pixels and released would open itself. Not
    /// observed: nothing draws it.
    @ObservationIgnored var ownDrag: [String] = []

    /// The paths a drag of `entry` carries: the whole selection when the row
    /// is part of it, otherwise the row alone, selected first — the way every
    /// file manager selects what is being dragged.
    func dragPaths(for entry: FileEntry) -> [String] {
        // A server's rows have no path another program could open; they are
        // dragged inside the window instead (`dragRemote`).
        if RemoteURL.isRemote(entry.path) { return [] }
        dismissContext()
        // A right press that became a drag opens no menu on its release.
        rightDragged = true
        // It became a drag, so the press on one of several rows keeps them.
        collapseOnRelease = nil
        let selection = selectedEntries
        if selection.contains(entry) {
            ownDrag = selection.map(\.path)
        } else {
            tabSet.updateCurrent { $0.selected = entry.path }
            ownDrag = [entry.path]
        }
        return ownDrag
    }

    /// A drop is a place to go, not a copy. Copying files is an operation
    /// this sketch does not do.
    func acceptDrop(_ urls: [URL]) {
        let paths = urls.map(\.path)
        if !ownDrag.isEmpty, paths == ownDrag {
            ownDrag = []
            return
        }
        guard let url = urls.first else { return }
        go(url.path)
    }
}

/// The same default application the context menu shows, with xdg-open as fallback.
///
/// Also where the open is reported to the file index, for LavaFind's Recent:
/// here rather than in `activate`, so a session built with a stand-in
/// `openFile` — a test — never writes into the user's real index.
enum OpenLocation {
    static func file(_ path: String) -> Bool {
        MimeApps.invalidateDefaults()
        let mime = MimeApps.type(of: path, isDirectory: false)
        // Unknown extensions still need the desktop's content sniffing; do
        // not launch a generic octet-stream default for a guessed type.
        if mime != "application/octet-stream",
           let app = MimeApps.preferredApplication(for: mime, applications: DesktopEntry.installed()) {
            guard app.launch(files: [path]) else { return false }
            LavaHost.noteOpened(path, appId: "LavaExplorer")
            return true
        }
        guard let opener = which(Desktop.openProgram) else { return false }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: opener)
        process.arguments = [path]
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
            LavaHost.noteOpened(path, appId: "LavaExplorer")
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

/// A Cancel that crosses threads: set on the frame loop, read by a worker
/// between blocks. A lock rather than an atomic because it is read once per
/// 64 KiB, where the difference is nothing.
final class CancelFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var cancelled = false

    var isCancelled: Bool {
        lock.lock()
        defer { lock.unlock() }
        return cancelled
    }

    func cancel() {
        lock.lock()
        cancelled = true
        lock.unlock()
    }
}
