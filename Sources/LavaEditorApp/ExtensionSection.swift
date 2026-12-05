import Foundation
import LavaExtensionProtocol
import LavaModelRuntime
import LavaUI
import Observation

/// A `sidebarSection`'s rows: what the model said is under each row asked
/// about, which rows are open, and which is selected.
///
/// Rows are asked for when the section is first shown, when a row is opened,
/// after one of the model's actions, from the header's refresh button, and
/// when the model says they changed (`ModelNotice`). Asking is a blocking
/// call into `ModelCommands`, so it runs on a worker; an answer to a question
/// asked again since is dropped. Everything else is the UI loop's.
@Observable
final class ExtensionSectionModel {
    struct Row: Identifiable {
        let item: SectionItem
        let depth: Int
        let isExpanded: Bool
        var id: String { item.id }
    }

    let installed: InstalledCommand
    /// The folder the rows were asked about; a different one is a different
    /// section (`EditorSession.extensionSections`).
    let root: String

    /// What each row (by id; nil for the top) was answered with.
    private(set) var children: [String?: [SectionItem]] = [:]
    var expanded: Set<String> = []
    var selected: String?
    var hovered: String?
    /// The right-click menu, while it is open.
    var menu: MenuAnchor?

    struct MenuAnchor {
        let item: SectionItem
        let x: Float
        let y: Float
    }
    /// The top rows' failure, shown in their place.
    private(set) var error: String?
    /// Rows the model asked to start open, once each: after that, open or
    /// closed is the user's.
    @ObservationIgnored private var defaulted: Set<String> = []
    @ObservationIgnored private var asked: [String?: Int] = [:]
    @ObservationIgnored let scroll = ScrollPosition()

    init(installed: InstalledCommand, root: String) {
        self.installed = installed
        self.root = root
    }

    var isLoaded: Bool { children[nil] != nil }

    /// The rows to draw, opened rows' rows under them.
    var rows: [Row] {
        var out: [Row] = []
        func walk(_ parent: String?, depth: Int) {
            for item in children[parent] ?? [] {
                let open = item.hasChildren && expanded.contains(item.id)
                out.append(Row(item: item, depth: depth, isExpanded: open))
                if open { walk(item.id, depth: depth + 1) }
            }
        }
        walk(nil, depth: 0)
        return out
    }

    /// Asks for `parent`'s rows. `context` is read now, on the UI loop.
    func load(_ parent: String?, in session: EditorSession) {
        guard let commands = session.modelCommands else {
            error = "Extensions are not running in this window."
            return
        }
        let generation = (asked[parent] ?? 0) &+ 1
        asked[parent] = generation
        let invocation = EditorInvocation.sectionChildren(commandID: installed.command.id, parentID: parent,
                                                         context: session.sectionContext)
        let installed = installed, root = root, log = session.extensionLog.sink
        let owner = SectionRef(self), sessionRef = SectionSessionRef(session)
        DispatchQueue.global(qos: .userInitiated).async {
            let answer = Result { try commands.invoke(installed, invocation, root: root, timeout: 15) }
            MainQueue.async {
                guard let section = owner.section, section.asked[parent] == generation else { return }
                section.apply(answer, to: parent, in: sessionRef.session, log: log)
            }
        }
    }

    private func apply(_ answer: Result<InvocationResult, Error>, to parent: String?, in session: EditorSession?,
                       log: ExtensionLogSink) {
        let failure: String?
        switch answer {
        case .success(let result):
            if let message = result.error {
                failure = message
            } else {
                failure = nil
                let items = result.sectionItems ?? []
                children[parent] = items
                for item in items where item.hasChildren && item.startsExpanded && !defaulted.contains(item.id) {
                    defaulted.insert(item.id)
                    expanded.insert(item.id)
                }
                // An opened row whose rows were never asked for — opened by
                // default just now, or open before a refresh dropped them.
                if let session {
                    for item in items where item.hasChildren && expanded.contains(item.id) && children[item.id] == nil {
                        load(item.id, in: session)
                    }
                }
            }
        case .failure(let error):
            failure = error.localizedDescription
        }
        guard let failure else {
            if parent == nil { error = nil }
            return
        }
        log.failure("\(installed.command.title): \(failure)", from: installed.extensionID + "/model")
        if parent == nil {
            error = failure
            children[nil] = nil
        }
    }

    /// Asks again for `itemID`'s rows, or — nil — the top's and every
    /// opened row's, keeping what is open and selected.
    func reload(_ itemID: String?, in session: EditorSession) {
        if let itemID {
            if children[itemID] != nil || children[nil] == nil { load(itemID, in: session) }
            return
        }
        load(nil, in: session)
        for id in expanded where children[id] != nil { load(id, in: session) }
    }

    func toggle(_ item: SectionItem, in session: EditorSession) {
        guard item.hasChildren else { return }
        if expanded.remove(item.id) == nil {
            expanded.insert(item.id)
            if children[item.id] == nil { load(item.id, in: session) }
        }
    }

    /// A row's action, then the section again: whatever it did is usually
    /// something the rows show.
    func run(_ action: SectionAction, on item: SectionItem, in session: EditorSession) {
        guard let commands = session.modelCommands else { return }
        let invocation = EditorInvocation.sectionAction(commandID: installed.command.id, itemID: item.id,
                                                       actionID: action.id, context: session.sectionContext)
        let installed = installed, root = root, title = action.title
        let owner = SectionRef(self), sessionRef = SectionSessionRef(session)
        DispatchQueue.global(qos: .userInitiated).async {
            let answer = Result { try commands.invoke(installed, invocation, root: root, timeout: 30) }
            MainQueue.async {
                guard let session = sessionRef.session else { return }
                switch answer {
                case .success(let result):
                    if let message = result.error ?? result.message { session.notice = message }
                case .failure(let error):
                    session.notice = "\(title): \(error.localizedDescription)"
                }
                owner.section?.reload(nil, in: session)
            }
        }
    }

}

private final class SectionRef: @unchecked Sendable {
    weak var section: ExtensionSectionModel?
    init(_ section: ExtensionSectionModel) { self.section = section }
}

private final class SectionSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}

extension EditorSession {
    /// What a section is told about the window when it is asked for rows.
    var sectionContext: SectionContext {
        SectionContext(projectRoot: extensionWorkspaceRoot,
                       selectedPaths: project?.selected.map { [$0] } ?? [],
                       activePath: active.url?.path ?? "")
    }

    /// The installed sections of `container`, each with its rows — made, and
    /// asked for their top rows, the first time a panel shows them, and made
    /// again when the folder changed.
    func extensionSections(in container: ExtensionCommand.SectionContainer,
                           of extensionID: String? = nil) -> [ExtensionSectionModel] {
        let root = extensionWorkspaceRoot
        return extensions.commands
            .filter { $0.command.kind == .sidebarSection && $0.command.container == container }
            // An extension's own container holds its own sections only.
            .filter { container.isBuiltIn || $0.extensionID == extensionID }
            .map { installed in
                let key = installed.sidebarKey
                if let existing = sectionModels[key], existing.root == root,
                   existing.installed.library == installed.library {
                    return existing
                }
                let section = ExtensionSectionModel(installed: installed, root: root)
                sectionModels[key] = section
                // Asked after this body, not during it: the answer changes
                // observed state, which a body may not.
                let owner = SectionSessionRef(self), weak = SectionRef(section)
                MainQueue.async {
                    guard let session = owner.session, let section = weak.section else { return }
                    section.load(nil, in: session)
                }
                return section
            }
    }

    /// The model said a section's rows changed.
    func sectionNotice(_ notice: ModelNotice, from extensionID: String) {
        switch notice {
        case .sectionChanged(let commandID, let itemID):
            sectionModels["\(extensionID)/\(commandID)"]?.reload(itemID, in: self)
        case .decorationsChanged(let commandID):
            refreshDecorations(only: "\(extensionID)/\(commandID)")
        case .output(let channel, let text, let clear, let show):
            extensionOutputArrived(channel, text: text, clear: clear, show: show, from: extensionID)
        case .languageServerOutput, .languageServerExited:
            // `ModelCommands` hands these to the session's client.
            break
        }
    }

    /// The model started again — reattached to a host, or restarted after a
    /// failure — and knows nothing of what it said: ask for everything.
    func sectionModelRestarted(_ extensionID: String) {
        for section in sectionModels.values where section.installed.extensionID == extensionID {
            section.reload(nil, in: self)
        }
        for installed in extensions.commands
        where installed.extensionID == extensionID && installed.command.kind == .fileDecorations {
            refreshDecorations(only: installed.sidebarKey)
        }
    }

    /// A row's click: its file, if it names one inside the folder. The model
    /// confines its own `open_file` to its workspace; this path it only
    /// described, so the editor confines it.
    func openSectionItem(_ item: SectionItem, from section: ExtensionSectionModel) {
        guard !item.openPath.isEmpty else { return }
        let path = URL(fileURLWithPath: item.openPath, relativeTo: URL(fileURLWithPath: section.root, isDirectory: true))
            .standardizedFileURL.path
        let root = URL(fileURLWithPath: section.root).standardizedFileURL.path
        guard path == root || path.hasPrefix(root.hasSuffix("/") ? root : root + "/") else {
            extensionLog.sink.failure("\(item.openPath) is outside the folder; not opened.",
                                      from: section.installed.extensionID + "/model")
            return
        }
        perform(.openFile(path: path, line: item.openLine, column: item.openColumn),
                from: section.installed.extensionID)
    }
}

/// The sections extensions add to a panel, after its own: each under a
/// folding header with a refresh button.
enum ExtensionSectionsBuilder {
    static func sections(_ container: ExtensionCommand.SectionContainer, of extensionID: String? = nil,
                         session: EditorSession, sections state: SidebarSections,
                         appearance: EditorAppearance) -> [SectionStack.Section] {
        let font = session.fonts.tab ?? FontStore.default
        let rowH = session.projectRowHeight
        return session.extensionSections(in: container, of: extensionID).map { section in
            let id = "ext:" + section.installed.sidebarKey
            return SectionStack.Section(
                id: id,
                header: SidebarSectionHeader(
                    id: "section-" + section.installed.sidebarKey, title: section.installed.command.title,
                    collapsed: state.isCollapsed(id), font: font, theme: appearance.theme, rowHeight: rowH,
                    onToggle: { state.toggle(id) },
                    onRefresh: { [weak session] in
                        guard let session else { return }
                        section.reload(nil, in: session)
                    }),
                isCollapsed: state.isCollapsed(id), minHeight: 60
            ) {
                ExtensionSectionView(session: session, section: section, appearance: appearance)
            }
        }
    }
}

/// A `sidebarSection`'s body: its rows, drawn as the Explorer draws its own.
struct ExtensionSectionView: View {
    @Bindable var session: EditorSession
    let section: ExtensionSectionModel
    let appearance: EditorAppearance

    var body: some View {
        let theme = appearance.theme
        let font = session.fonts.tab ?? FontStore.default
        let rowH = session.projectRowHeight
        let colors = GitMarkColors(appearance)
        // Read here so a change of either redraws the rows the lazy list built.
        let selected = section.selected, hovered = section.hovered
        let rows = section.rows
        let menuStyle = TabContextMenu.style(theme: theme)
        return VStack(flexGrow: 1, spacing: 0) {
            if let error = section.error {
                Text(error, color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14))
            } else if !section.isLoaded {
                Text("Loading…", color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14))
            } else if rows.isEmpty {
                Text("Nothing here.", color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14))
            } else {
                ScrollView(.vertical, position: section.scroll) {
                    LazyVStack(rows, rowHeight: rowH) { row in
                        self.row(row, selected: row.id == selected, hovered: row.id == hovered,
                                 font: font, rowH: rowH, colors: colors, theme: theme)
                    }
                }
                .flexGrow(1)
            }
        }
        .overlay(
            isPresented: Binding(get: { section.menu != nil }, set: { if !$0 { section.menu = nil } }),
            placement: SourceControlMenu.placement(section.menu?.x ?? 0, section.menu?.y ?? 0),
            style: menuStyle.overlayStyle
        ) {
            if let menu = section.menu {
                let panel = MenuDropdownPanel(
                    entries: menu.item.actions.map { .item(MenuItemModel(id: MenuID($0.id), title: $0.title)) },
                    onActivate: { [section, session] id in
                        section.menu = nil
                        guard let action = menu.item.actions.first(where: { $0.id == id.raw }) else { return }
                        section.run(action, on: menu.item, in: session)
                    },
                    style: menuStyle
                )
                if let font = session.fonts.tab { panel.font(font) } else { panel }
            }
        }
        .agentId("section-\(section.installed.sidebarKey)")
    }

    static func ink(_ tone: SectionTone, colors: GitMarkColors, theme: Theme) -> Color {
        switch tone {
        case .normal: return theme.textPrimary
        case .dim: return colors.detail
        case .added: return colors.added
        case .modified: return colors.modified
        case .deleted, .error: return colors.deleted
        case .conflicted: return colors.conflicted
        case .warning: return theme.warningTone.ink
        case .info: return theme.accent
        }
    }

    /// The width a row's button takes, at the row's end.
    private static let actionWidth: Float = 24

    private func row(_ row: ExtensionSectionModel.Row, selected: Bool, hovered: Bool, font: UIFont?, rowH: Float,
                     colors: GitMarkColors, theme: Theme) -> some View {
        let item = row.item, section = self.section, session = self.session
        let scale = appearance.scale
        let ink = Self.ink(item.tone, colors: colors, theme: theme)
        // Drawn in the row's own canvas and found by x, as Source Control's
        // are: a button of its own would take the hover from the row, and
        // the buttons go with it.
        let buttons = hovered ? item.actions.filter { $0.icon != nil } : []
        let actionWidth = Self.actionWidth * scale
        return Canvas(label: "section-row", width: .pct(100), height: .pt(rowH), onGesture: { gesture in
            if gesture.phase == .began, gesture.button == PointerButton.right {
                section.selected = item.id
                if !item.actions.isEmpty {
                    section.menu = ExtensionSectionModel.MenuAnchor(item: item, x: gesture.windowX, y: gesture.windowY)
                }
                return
            }
            guard gesture.phase == .ended, gesture.button == PointerButton.left,
                  gesture.localX >= 0, gesture.localX < gesture.frame.w,
                  gesture.localY >= 0, gesture.localY < gesture.frame.h else { return }
            let right = gesture.frame.w - 10
            let slot = Int((right - gesture.localX) / actionWidth)
            if gesture.localX < right, slot >= 0, slot < buttons.count {
                section.run(buttons[buttons.count - 1 - slot], on: item, in: session)
                return
            }
            section.selected = item.id
            section.toggle(item, in: session)
            session.openSectionItem(item, from: section)
        }, onHover: { inside in
            if inside { section.hovered = item.id } else if section.hovered == item.id { section.hovered = nil }
        }) { list, frame in
            guard let font else { return }
            if selected {
                list.roundedRect(x: frame.x + 6, y: frame.y + 1, w: frame.w - 12, h: frame.h - 2,
                                 color: theme.selectionFill, radius: 5)
            }
            let indent = frame.x + (12 + Float(row.depth) * 14) * scale
            let midY = frame.y + frame.h / 2
            if item.hasChildren {
                let c = theme.textSecondary
                if row.isExpanded {
                    list.line(x1: indent, y1: midY - 2, x2: indent + 4, y2: midY + 2, color: c)
                    list.line(x1: indent + 4, y1: midY + 2, x2: indent + 8, y2: midY - 2, color: c)
                } else {
                    list.line(x1: indent + 2, y1: midY - 4, x2: indent + 6, y2: midY, color: c)
                    list.line(x1: indent + 6, y1: midY, x2: indent + 2, y2: midY + 4, color: c)
                }
            }
            var textX = indent + 14 * scale
            if let icon = item.icon {
                let size = 14 * scale
                list.strokeIcon(icon.map(IconShape.path), x: textX - 2, y: midY - size / 2, size: size,
                                color: ink, strokeWidth: 2)
                textX += size + 4
            }
            let textY = frame.y + (frame.h - font.lineHeight) / 2
            var right = frame.x + frame.w - 10
            for (i, action) in buttons.reversed().enumerated() {
                let size = 14 * scale
                let x = right - Float(i + 1) * actionWidth
                list.strokeIcon((action.icon ?? []).map(IconShape.path), x: x + (actionWidth - size) / 2,
                                y: midY - size / 2, size: size, color: theme.textSecondary, strokeWidth: 2)
            }
            right -= Float(buttons.count) * actionWidth
            if !item.badge.isEmpty {
                let tw = font.shapedRun(item.badge).width
                let w = max(18, tw + 10), h: Float = 18
                right -= w
                list.roundedRect(x: right, y: midY - h / 2, w: w, h: h, color: theme.selectionFill, radius: h / 2)
                list.text(item.badge, x: right + (w - tw) / 2 - 4, y: textY, w: w, h: font.lineHeight,
                          color: ink, font: font)
                right -= 6
            }
            list.pushClip(x: textX, y: frame.y, w: max(0, right - textX), h: frame.h)
            list.text(item.label, x: textX - 4, y: textY, w: right - textX, h: font.lineHeight,
                      color: ink, font: font)
            if !item.description.isEmpty {
                let x = textX + font.shapedRun(item.label).width + 8
                list.text(item.description, x: x - 4, y: textY, w: max(0, right - x), h: font.lineHeight,
                          color: theme.textDim, font: font)
            }
            list.popClip()
        }
        // The same chip as the Explorer's rows; see `ProjectExplorer.row`.
        .hoverBackground(selected ? .clear : theme.hover)
        .hoverInset(horizontal: 6, vertical: 1)
        .cornerRadius(5)
        .hoverSnap()
        .cursor(.pointer)
        .tooltip(item.tooltip)
        .agentId("section-row-\(item.id)")
    }
}
