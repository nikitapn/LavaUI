import Foundation
import LavaExplorerCore
import LavaProjectCore
import LavaUI

/// Colours for what git says about a row.
struct GitMarkColors {
    let modified: Color
    let added: Color
    let deleted: Color
    let conflicted: Color
    let detail: Color

    init(_ appearance: EditorAppearance) {
        let theme = appearance.theme
        if theme.panel.luminance > 0.5 {
            // These labels are drawn over the selection fill as well as the panel.
            modified = theme.warningTone.ink.mixed(with: .black, 0.16)
            added = theme.successTone.ink.mixed(with: .black, 0.16)
            deleted = theme.dangerTone.ink.mixed(with: .black, 0.16)
            conflicted = Color(rgb24: 0x78_27_69)
            detail = theme.textSecondary.mixed(with: theme.textPrimary, 0.25)
        } else {
            modified = Color(rgb24: 0xe2_b4_5c)
            added = Color(rgb24: 0x7c_c4_63)
            deleted = Color(rgb24: 0xe0_6c_67)
            conflicted = Color(rgb24: 0xd5_7c_d0)
            detail = theme.textDim
        }
    }

    func color(_ mark: GitMark?, theme: Theme) -> Color {
        switch mark {
        case nil: return theme.textPrimary
        case .ignored?: return detail
        case .untracked?, .added?: return added
        case .modified?, .renamed?: return modified
        case .deleted?: return deleted
        case .conflicted?: return conflicted
        }
    }
}

/// What the sidebar is showing — VS Code's activity bar, as a row of icons
/// under the window's buttons: the editor's own views, then each installed
/// `sidebarView` extension's (`EditorSession.sidebarViews`).
enum SidebarView: Hashable {
    case explorer, search, sourceControl, agents
    /// An extension's view, by `InstalledCommand.sidebarKey`.
    case extensionView(String)

    static let builtIn: [SidebarView] = [.explorer, .search, .sourceControl, .agents]

    /// What the saved session keeps. An extension's view is `ext:` and its
    /// key, so one uninstalled since reads back as nothing and the window
    /// opens on the Explorer.
    var rawValue: String {
        switch self {
        case .explorer: return "explorer"
        case .search: return "search"
        case .sourceControl: return "sourceControl"
        case .agents: return "agents"
        case .extensionView(let key): return "ext:" + key
        }
    }

    init?(rawValue: String) {
        if rawValue.hasPrefix("ext:") {
            let key = String(rawValue.dropFirst(4))
            guard !key.isEmpty else { return nil }
            self = .extensionView(key)
            return
        }
        guard let view = Self.builtIn.first(where: { $0.rawValue == rawValue }) else { return nil }
        self = view
    }

    /// The editor's own views' titles; an extension's is its manifest's
    /// (`EditorSession.sidebarTitle`).
    var builtInTitle: String? {
        switch self {
        case .explorer: return "Explorer"
        case .search: return "Search"
        case .sourceControl: return "Source Control"
        case .agents: return "Agents"
        case .extensionView: return nil
        }
    }
}

/// The left of the window: the window's buttons, the row of views, and
/// whichever view is chosen. Each view is its own type in its own file —
/// `ProjectExplorer` below, `SearchPanel`, `SourceControlPanel`.
struct ProjectSidebar: View {
    @Bindable var session: EditorSession
    let project: ProjectSession
    let appearance: EditorAppearance
    private var activityFocused: Binding<Bool> {
        Binding(get: { [project] in project.activityFocused }, set: { [project] in project.activityFocused = $0 })
    }

    var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            titleStrip
            ActivityBar(session: session, project: project, appearance: appearance,
                        isFocused: activityFocused)
            switch session.sidebarView {
            case .explorer:
                ProjectExplorer(session: session, project: project, appearance: appearance)
            case .search:
                SearchPanel(session: session, project: project, appearance: appearance,
                            activityFocused: activityFocused)
            case .sourceControl:
                SourceControlPanel(session: session, project: project, appearance: appearance)
            case .agents:
                AgentsPanel(session: session, project: project, appearance: appearance)
            case .extensionView(let key):
                if let installed = session.sidebarExtension(key), installed.command.kind == .sidebarContainer {
                    ExtensionContainerPanel(session: session, installed: installed, appearance: appearance)
                } else {
                    ExtensionSidebarPanel(session: session, key: key, appearance: appearance)
                }
            }
        }
        .background(appearance.theme.panel)
    }

    /// The window's buttons and somewhere to drag it by, at the height of
    /// the tab strip beside it so the two read as one bar.
    private var titleStrip: some View {
        HStack(alignment: .center, spacing: 0) {
            if WindowBridge.drawsOwnChrome {
                WindowControls(style: appearance.windowControls)
                .flexShrink(0)
            }
            Spacer()
                .frame(minWidth: 32)
            BranchChip(session: session, project: project, appearance: appearance)
                .agentId("project-branch")
        }
        .padding(EdgeInsets(top: 8, leading: 14, bottom: 8, trailing: 14))
        .windowDrag()
    }
}

/// The folder's files: a header with the folder (or workspace) and branch,
/// then the tree.
struct ProjectExplorer: View {
    @Bindable var session: EditorSession
    let project: ProjectSession
    let appearance: EditorAppearance
    @State private var menu: ProjectContextMenu.Anchor? = nil

    var body: some View {
        let theme = appearance.theme
        let font = session.fonts.tab ?? FontStore.default
        let rowH = session.projectRowHeight
        let colors = GitMarkColors(appearance)
        // Read here, in the body, and handed to the rows: they are built by
        // the lazy list as it lays out, outside this body's observation, so
        // a selection read only there was never observed — the arrows moved
        // it and the highlight stayed where it was until something else
        // rebuilt the tree.
        let selected = project.selected
        // The same for the row being renamed, which swaps that row for a field.
        let renaming = project.renaming
        // And for the marks: an extension's arrive on their own, with nothing
        // else changing, and were never drawn until something else rebuilt
        // the tree.
        let gitMarks = project.decorations
        let extensionMarks = project.extensionMarks
        let menuStyle = TabContextMenu.style(theme: theme)
        return VStack(flexGrow: 1, spacing: 0) {
            header(theme: theme)
            // The folder's files are the first section, with no header of
            // their own — the panel's is the folder's name; sections after
            // them fold and are sized beside them (`SidebarSections`).
            SectionStack(weights: project.sections.weightsBinding,
                         style: SectionStack.sidebarStyle(theme)) {
                SectionStack.Section(id: "files", header: EmptyView(), minHeight: 60, initialWeight: 2) {
                    ScrollView(.vertical, position: project.scroll) {
                        LazyVStack(project.rows, rowHeight: rowH) { entry in
                            row(entry, isSelected: entry.node.path == selected,
                                isRenaming: entry.node.path == renaming,
                                gitMarks: gitMarks, extensionMarks: extensionMarks,
                                font: font, rowH: rowH, colors: colors, theme: theme)
                        }
                    }
                    .flexGrow(1)
                    .onFrame { [project] frame in
                        project.viewportHeight = frame.h
                        project.viewportTop = frame.y
                    }
                    // A right click selects the row under it — or nothing, below the
                    // last row, which means the project's top — and opens the menu
                    // there. Found from the pointer rather than per row: the space
                    // below the rows has no row to ask.
                    .onAnyPress { [project] button in
                        guard button == PointerButton.right else { return }
                        let point = PointerState.window
                        let path = project.row(atWindowY: point.y, rowHeight: rowH)?.node.path
                        if let path { project.selected = path }
                        menu = ProjectContextMenu.Anchor(path: path, x: point.x, y: point.y)
                    }
                    // A click on a row gives the tree the keyboard, as in any file
                    // tree; the arrows then walk it (`ProjectTree.step`).
                    .focusable(onKey: { [session, project] event in
                        Self.handleKey(event, session: session, project: project, rowHeight: rowH)
                    }, onChar: { [session, project] character in
                        Self.jump(character, session: session, project: project, rowHeight: rowH)
                    })
                    .focused(Binding(get: { project.treeFocused }, set: { project.treeFocused = $0 }))
                    .agentId("project-rows")
                }
                ExtensionSectionsBuilder.sections(.explorer, session: session, sections: project.sections,
                                                  appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { menu != nil }, set: { if !$0 { menu = nil } }),
            placement: OverlayPlacement { [menu] context in
                let width = context.idealSize.width
                let height = context.idealSize.height
                let x = min(max(0, menu?.x ?? 0), max(0, context.viewport.width - width))
                let y = min(max(0, menu?.y ?? 0), max(0, context.viewport.height - height))
                return OverlayFrame(x: x, y: y, width: width, height: height)
            },
            style: menuStyle.overlayStyle
        ) {
            if let menu {
                ProjectContextMenu(session: session, project: project, path: menu.path, style: menuStyle) {
                    self.menu = nil
                }
            }
        }
    }

    /// Arrows, Home/End and the page keys move and fold (`ProjectTree.step`),
    /// and a file they land on opens in the preview tab. Enter keeps that
    /// file (the tab stops being a preview) and hands the keyboard to it, or
    /// folds a folder; Space folds a folder too.
    private static func handleKey(
        _ event: KeyEvent, session: EditorSession, project: ProjectSession, rowHeight: Float
    ) -> Bool {
        // Ctrl+Up leaves the rows, selection and all, for the row of views
        // above them — where Down or Enter comes back.
        if event.mods == KeyMods.control, event.key == KeyCode.up {
            project.treeFocused = false
            project.activityFocused = true
            return true
        }
        // Anything held with the key is somebody else's shortcut.
        guard event.mods == 0 else { return false }
        switch event.key {
        case KeyCode.f2:
            session.beginRename()
            return true
        case KeyCode.delete:
            session.trashSelected()
            // The row that took its place is shown, as one the arrows reach is.
            if let path = project.selected,
               project.rows.contains(where: { $0.node.path == path && !$0.node.isDirectory }) {
                session.open([project.tree.url(of: path)], mode: .treeClick)
            }
            return true
        default:
            break
        }
        // A key that moves the selection ends a typed-name run.
        project.typeAhead.reset()
        let page = max(1, Int(project.viewportHeight / max(1, rowHeight)) - 1)
        let key: ProjectTreeKey
        switch event.key {
        case KeyCode.up: key = .up
        case KeyCode.down: key = .down
        case KeyCode.left: key = .left
        case KeyCode.right: key = .right
        case KeyCode.home: key = .home
        case KeyCode.end: key = .end
        case KeyCode.pageUp: key = .pageUp(rows: page)
        case KeyCode.pageDown: key = .pageDown(rows: page)
        case KeyCode.enter, KeyCode.space:
            guard let path = project.selected,
                  let row = project.rows.first(where: { $0.node.path == path })
            else { return true }
            if row.node.isDirectory {
                project.toggle(path)
            } else if event.key == KeyCode.enter {
                session.open([project.tree.url(of: path)], mode: .treeDoubleClick)
                session.controller.focus()
            }
            return true
        default:
            return false
        }
        let step = ProjectTree.step(key, from: project.selected, in: project.rows)
        project.apply(step, rowHeight: rowHeight)
        // A file the arrows land on is shown at once, in the preview tab, so
        // the editor beside the tree always says which row the keys are on —
        // no second "keyboard is here" outline to tell apart from the
        // selection. The keyboard stays on the tree.
        if case .select(let path) = step,
           project.rows.contains(where: { $0.node.path == path && !$0.node.isDirectory }) {
            session.open([project.tree.url(of: path)], mode: .treeClick)
        }
        return true
    }

    /// A letter typed at the tree goes to the row whose name starts with what
    /// has been typed (`ProjectTypeAhead`); a file it reaches is shown, as the
    /// arrows show one. Whitespace is left alone — Space folds a folder.
    private static func jump(
        _ character: Character, session: EditorSession, project: ProjectSession, rowHeight: Float
    ) -> Bool {
        guard !character.isWhitespace, !character.isNewline else { return false }
        guard let path = project.typeAhead.type(
            character, at: FrameScheduler.now(), from: project.selected, in: project.rows
        ) else { return true }
        if path == project.selected { return true }
        project.apply(.select(path), rowHeight: rowHeight)
        if project.rows.contains(where: { $0.node.path == path && !$0.node.isDirectory }) {
            session.open([project.tree.url(of: path)], mode: .treeClick)
        }
        return true
    }

    private func header(theme: Theme) -> some View {
        HStack(padding: 0, alignment: .center, spacing: 8) {
            // The workspace when one is open — it is what the user named this
            // window's contents — and the folder otherwise.
            Text(session.workspaceName ?? project.name, color: .primary,
                 font: session.fonts.tabSelected, lineLimit: 1)
                .agentId("project-name")
        }
        .padding(EdgeInsets(top: 10, leading: 14, bottom: 8, trailing: 10))
    }

    private func row(
        _ row: ProjectRow, isSelected: Bool, isRenaming: Bool, gitMarks: GitDecorations,
        extensionMarks: ProjectDecorations, font: UIFont?, rowH: Float, colors: GitMarkColors, theme: Theme
    ) -> AnyView {
        if isRenaming {
            return AnyView(renameField(row, font: font, rowH: rowH, theme: theme))
        }
        let mark = gitMarks.mark(for: row.node)
        // An extension's colour over git's: what it marks — an error, a
        // warning — is the louder news. Its badges go before git's letter.
        let extra = extensionMarks.mark(for: row.node.path, isDirectory: row.node.isDirectory)
        let session = self.session
        let imageEditor = session.imageEditor
        let project = self.project
        let canvas = Canvas(
            label: "project-row",
            width: .pct(100), height: .pt(rowH),
            onGesture: { gesture in
                guard gesture.phase == .began, gesture.button == PointerButton.left else { return }
                if row.node.isDirectory {
                    project.selected = row.node.path
                    project.toggle(row.node.path)
                } else {
                    session.openFromTree(row.node.path, clicks: gesture.clickCount)
                }
            }
        ) { list, frame in
            guard let font else { return }
            if isSelected {
                list.roundedRect(
                    x: frame.x + 6, y: frame.y + 1, w: frame.w - 12, h: frame.h - 2,
                    color: theme.selectionFill, radius: 5
                )
            }
            let indent = frame.x + (12 + Float(row.depth) * 14) * appearance.scale
            let midY = frame.y + frame.h / 2
            let ink = extra?.tone.map { ExtensionSectionView.ink($0, colors: colors, theme: theme) }
                ?? colors.color(mark, theme: theme)
            if !row.node.isDirectory {
                // In the column a folder's chevron takes, so a file's name lines
                // up with its sibling folders' names.
                FileIcons.draw(row.node.name, in: list, x: indent - 3 * appearance.scale, y: midY - 7 * appearance.scale, size: 14 * appearance.scale,
                               theme: theme, editor: imageEditor)
            }
            if row.node.isDirectory {
                // A chevron: right when closed, down when open.
                let c = theme.textSecondary
                if row.isExpanded {
                    list.line(x1: indent, y1: midY - 2, x2: indent + 4, y2: midY + 2, color: c)
                    list.line(x1: indent + 4, y1: midY + 2, x2: indent + 8, y2: midY - 2, color: c)
                } else {
                    list.line(x1: indent + 2, y1: midY - 4, x2: indent + 6, y2: midY, color: c)
                    list.line(x1: indent + 6, y1: midY, x2: indent + 2, y2: midY + 4, color: c)
                }
            }
            let textX = indent + 14 * appearance.scale
            let textY = frame.y + (frame.h - font.lineHeight) / 2
            var right = frame.x + frame.w - 14
            if let letter = mark?.letter, !row.node.isDirectory {
                let w = font.shapedRun(letter).width
                right -= w
                list.text(letter, x: right - 4, y: textY, w: w + 8, h: font.lineHeight,
                          color: ink, font: font)
                right -= 8
            } else if (mark != nil && mark != .ignored) || (extra?.tone?.loudness ?? 0) > 0, row.node.isDirectory {
                // A folder says only that something below it changed.
                list.roundedRect(x: right - 6, y: midY - 3, w: 6, h: 6, color: ink, radius: 3)
                right -= 12
            }
            for badge in (extra?.badges ?? []).reversed() {
                let w = font.shapedRun(badge).width
                right -= w
                list.text(badge, x: right - 4, y: textY, w: w + 8, h: font.lineHeight, color: ink, font: font)
                right -= 8
            }
            list.pushClip(x: textX, y: frame.y, w: max(0, right - textX), h: frame.h)
            list.text(row.node.name, x: textX - 4, y: textY, w: right - textX, h: font.lineHeight,
                      color: ink, font: font)
            list.popClip()
        }
        // The renderer's chip, the same shape as the selection fill. A
        // selected row states none: both go out in one draw list, so the
        // selection never shows with a hover wash over it.
        .hoverBackground(isSelected ? .clear : theme.hover)
        .hoverInset(horizontal: 6, vertical: 1)
        .cornerRadius(5)
        .hoverSnap()
        .cursor(.pointer)
        // Only a row an extension explained has a tooltip: an empty one is
        // still a tooltip, and a wrapper around every row besides.
        if let tooltip = extra?.tooltip, !tooltip.isEmpty { return AnyView(canvas.tooltip(tooltip)) }
        return AnyView(canvas)
    }

    /// The row while its name is edited (F2): the name in a field where the
    /// name was, the part before the extension selected. Enter renames,
    /// Escape leaves it, and a click elsewhere keeps a changed name.
    private func renameField(_ row: ProjectRow, font: UIFont?, rowH: Float, theme: Theme) -> some View {
        let session = self.session
        let project = self.project
        let stem = Rename.stemLength(of: row.node.name, isDirectory: row.node.isDirectory)
        // Where the name stands in a row (`indent + 14`), less the field's
        // own inset, so the text does not jump when the field appears.
        let lead = (26 + Float(row.depth) * 14) * appearance.scale - 8
        return HStack(spacing: 0) {
            TextField(
                text: Binding(get: { project.renameText }, set: { project.renameText = $0 }),
                font: font, autoFocus: true, selectionOnFocus: .leading(stem),
                onCancel: { session.endRename(keeping: false) },
                onSubmit: { session.commitRename() }
            )
            .focused(Binding(get: { project.renaming == row.node.path }, set: { focused in
                if !focused, project.renaming == row.node.path { session.endRename(keeping: true) }
            }))
            .flexGrow(1)
            .agentId("project-rename")
        }
        .padding(EdgeInsets(top: 1, leading: lead, bottom: 1, trailing: 8))
        .frame(height: .pt(rowH))
    }
}

/// The branch, in a sidebar header. A click opens the branch picker.
/// Shown while detached too, as "detached" — that is when switching back to
/// a branch is most wanted.
struct BranchChip: View {
    let session: EditorSession
    let project: ProjectSession
    let appearance: EditorAppearance

    var body: some View {
        if project.isInRepository {
            let session = self.session
            Text(project.branch ?? "detached", color: appearance.languageText, font: session.fonts.status,
                 hoverFill: appearance.languageFill.opacity(0.7), cornerRadius: 10, lineLimit: 1,
                 onClick: { session.openBranchPicker() })
                .padding(EdgeInsets(top: 3, leading: 9, bottom: 3, trailing: 9))
                .background(appearance.languageFill)
                .cornerRadius(10)
                .flexShrink(1)
                .cursor(.pointer)
                .tooltip("Switch Branch or Worktree")
        }
    }
}
