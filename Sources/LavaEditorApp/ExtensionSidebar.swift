import Foundation
import LavaUI

/// A `sidebarView` extension's running view, and the folder its model was
/// started in — a different folder is a different model.
final class SidebarGuest {
    let preview: GuestViewPreview
    let root: String

    init(preview: GuestViewPreview, root: String) {
        self.preview = preview
        self.root = root
    }
}

/// The activity bar's extension views: which there are, what they look like,
/// and the guest behind each.
///
/// A guest is the window's, not the panel's: `ProjectSidebar` drops the
/// panel's subtree whenever another view is chosen, and a view's state — a
/// filter typed, a test run going — has to survive that. While hidden it
/// costs nothing: it is laid out only when painted, and its model is idle
/// unless it has work of its own.
extension EditorSession {
    /// Every view the activity bar offers, the editor's own first.
    var sidebarViews: [SidebarView] {
        SidebarView.builtIn + extensions.commands
            .filter { $0.command.kind == .sidebarView || $0.command.kind == .sidebarContainer }
            .map { .extensionView($0.sidebarKey) }
    }

    /// A `sidebarView` or a `sidebarContainer`, by its key.
    func sidebarExtension(_ key: String) -> InstalledCommand? {
        extensions.commands.first {
            ($0.command.kind == .sidebarView || $0.command.kind == .sidebarContainer) && $0.sidebarKey == key
        }
    }

    /// Fold and size state for a `sidebarContainer`'s sections, the window's
    /// for as long as it is open, as the Explorer's are its folder's.
    func containerSections(_ key: String) -> SidebarSections {
        if let existing = sidebarContainerSections[key] { return existing }
        let sections = SidebarSections()
        sidebarContainerSections[key] = sections
        return sections
    }

    /// `view` if it can be shown, else the Explorer — an extension view whose
    /// extension has gone.
    func available(_ view: SidebarView) -> SidebarView {
        if case .extensionView(let key) = view, sidebarExtension(key) == nil { return .explorer }
        return view
    }

    func sidebarTitle(_ view: SidebarView) -> String {
        if let title = view.builtInTitle { return title }
        if case .extensionView(let key) = view, let installed = sidebarExtension(key) {
            return installed.command.title
        }
        return "Extension"
    }

    /// Lucide's `layout-grid` (ISC), for an extension that names no icon.
    static let extensionGlyph: [IconShape] = [
        .rect(x: 3, y: 3, width: 7, height: 7, rx: 1), .rect(x: 14, y: 3, width: 7, height: 7, rx: 1),
        .rect(x: 14, y: 14, width: 7, height: 7, rx: 1), .rect(x: 3, y: 14, width: 7, height: 7, rx: 1),
    ]

    func sidebarGlyph(_ view: SidebarView) -> [IconShape] {
        guard case .extensionView(let key) = view else { return ActivityBar.glyph(view) }
        return sidebarExtension(key)?.command.icon.map { $0.map(IconShape.path) } ?? Self.extensionGlyph
    }

    /// The running view for `key`, started on first use — and again if the
    /// folder changed under it. Nil when the extension is not installed.
    func sidebarGuest(_ key: String) -> GuestViewPreview? {
        guard let installed = sidebarExtension(key) else { return nil }
        let root = extensionWorkspaceRoot
        if let running = sidebarGuests[key] {
            if running.root == root { return running.preview }
            running.preview.close()
        }
        let model = installed.model.map {
            GuestViewPreview.ModelConfig(extensionID: installed.extensionID,
                                         instanceKey: "sidebar:\(installed.command.id)",
                                         module: $0, workspaceRoot: root, runtime: workspaceExtensions)
        }
        let actions = extensionActionHandler, extensionID = installed.extensionID
        let preview = GuestViewPreview(module: installed.library, model: model, extensionID: extensionID,
                                       log: extensionLog.sink,
                                       onEditorAction: { actions(extensionID, $0) })
        sidebarGuests[key] = SidebarGuest(preview: preview, root: root)
        return preview
    }

    /// Stops the sidebar views of extensions `changed` says changed; the
    /// next paint starts them from the modules on disk. Returns their ids.
    @discardableResult
    func restartSidebarGuests(where changed: (String) -> Bool) -> Set<String> {
        var restarted = Set<String>()
        for (key, running) in sidebarGuests where changed(running.preview.extensionID) {
            running.preview.close()
            sidebarGuests[key] = nil
            restarted.insert(running.preview.extensionID)
        }
        sidebarView = available(sidebarView)
        return restarted
    }
}

/// A `sidebarContainer`: its extension's sections that name it, stacked as
/// the Explorer stacks its own, under a header with its title.
struct ExtensionContainerPanel: View {
    @Bindable var session: EditorSession
    let installed: InstalledCommand
    let appearance: EditorAppearance

    var body: some View {
        let theme = appearance.theme
        let key = installed.sidebarKey
        let container = ExtensionCommand.SectionContainer(rawValue: installed.command.id)
        let state = session.containerSections(key)
        let sections = ExtensionSectionsBuilder.sections(container, of: installed.extensionID, session: session,
                                                         sections: state, appearance: appearance)
        return VStack(flexGrow: 1, spacing: 0) {
            HStack(padding: 0, alignment: .center, spacing: 8) {
                Text(installed.command.title, color: .primary, font: session.fonts.tabSelected, lineLimit: 1)
                    .agentId("extension-sidebar-title")
            }
            .padding(EdgeInsets(top: 10, leading: 14, bottom: 8, trailing: 10))
            if sections.isEmpty {
                Text("Nothing here: no section of this extension names it.", color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14))
                Spacer()
            } else {
                SectionStack(weights: state.weightsBinding, style: SectionStack.sidebarStyle(theme)) {
                    sections
                }
            }
        }
        .agentId("extension-container")
    }
}

/// An extension's view filling the sidebar under a header with its title.
struct ExtensionSidebarPanel: View {
    @Bindable var session: EditorSession
    let key: String
    let appearance: EditorAppearance

    var body: some View {
        let theme = appearance.theme
        return VStack(flexGrow: 1, spacing: 0) {
            HStack(padding: 0, alignment: .center, spacing: 8) {
                Text(session.sidebarTitle(.extensionView(key)), color: .primary,
                     font: session.fonts.tabSelected, lineLimit: 1)
                    .agentId("extension-sidebar-title")
            }
            .padding(EdgeInsets(top: 10, leading: 14, bottom: 8, trailing: 10))
            if let guest = session.sidebarGuest(key), let font = session.fonts.tab ?? FontStore.default {
                // The sidebar's face, not the document's: a view here sits
                // among the editor's own lists and should read as one.
                GuestViewCanvas(preview: guest, editor: session.imageEditor, font: font,
                                foreground: theme.textPrimary)
            } else {
                Text("This extension is no longer installed.", color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14))
            }
        }
        .agentId("extension-sidebar")
    }
}
