import LavaProjectCore
import LavaUI

/// Extensions → Manage Extensions…: every installed extension as a card,
/// with a search, to turn on or off — everywhere or for this workspace —
/// and to uninstall.
struct ExtensionManagerView: View {
    let session: EditorSession
    let manager: ExtensionManager
    let appearance: EditorAppearance

    static let placement = OverlayPlacement { context in
        let width = min(680, max(1, context.viewport.width - 32))
        let height = max(1, min(context.viewport.height * 0.8, context.viewport.height - 64))
        return OverlayFrame(x: (context.viewport.width - width) / 2, y: (context.viewport.height - height) / 2,
                            width: width, height: height)
    }

    static func style(session: EditorSession, manager: ExtensionManager, theme: Theme) -> OverlayStyle {
        var style = OverlayStyle(background: theme.panel, border: theme.border, cornerRadius: 14,
                                 padding: 0, scrim: Color(r: 0, g: 0, b: 0, a: 0.2), modal: true)
        style.onKey = { event in
            let shown = session.managedExtensions
            switch event.key {
            case KeyCode.escape:
                if manager.confirmingUninstall != nil { manager.confirmingUninstall = nil }
                else { session.closeExtensionManager() }
            case KeyCode.up,
                 KeyCode.p where event.control:
                manager.move(by: -1, in: shown.count)
            case KeyCode.down,
                 KeyCode.n where event.control:
                manager.move(by: 1, in: shown.count)
            case KeyCode.pageUp:
                manager.move(by: -5, in: shown.count)
            case KeyCode.pageDown:
                manager.move(by: 5, in: shown.count)
            case KeyCode.delete where event.control:
                if manager.selection < shown.count { manager.confirmingUninstall = shown[manager.selection].id }
            case KeyCode.enter:
                guard let id = manager.confirmingUninstall else { return false }
                manager.confirmingUninstall = nil
                session.uninstallExtension(id)
            default:
                return false
            }
            return true
        }
        style.onUnfocusedText = { character in
            guard !character.isNewline else { return }
            manager.query += String(character)
            manager.fieldFocused = true
        }
        return style
    }

    var body: some View {
        let theme = appearance.theme
        let session = self.session
        let manager = self.manager
        let shown = session.managedExtensions
        let selection = min(manager.selection, max(0, shown.count - 1))
        let installed = session.extensions.installed.count
        return VStack(spacing: 0) {
            HStack(alignment: .center, spacing: 8) {
                Text("Extensions", color: .primary, font: session.fonts.dialogHeading, lineLimit: 1)
                Spacer()
                Text(installed == 1 ? "1 installed" : "\(installed) installed",
                     color: .muted, font: session.fonts.status, lineLimit: 1)
                Text("✕", color: .secondary, font: session.fonts.tab, hoverFill: theme.hover, cornerRadius: 5,
                     onClick: { session.closeExtensionManager() })
                    .padding(EdgeInsets(top: 2, leading: 7, bottom: 2, trailing: 7))
                    .cursor(.pointer)
                    .agentId("extensions-close")
            }
            .padding(EdgeInsets(top: 12, leading: 16, bottom: 8, trailing: 12))

            HStack(alignment: .center, spacing: 8) {
                TextField(
                    text: Binding(get: { manager.query }, set: {
                        manager.query = $0
                        manager.selection = 0
                        manager.confirmingUninstall = nil
                    }),
                    placeholder: "Search extensions",
                    font: session.fonts.tab
                )
                .focused(Binding(get: { manager.fieldFocused }, set: { manager.fieldFocused = $0 }))
                .flexGrow(1)
                .agentId("extensions-search")
                ForEach(ExtensionManager.Filter.allCases, id: \.self) { filter in
                    self.chip(filter.rawValue, isActive: manager.filter == filter, theme: theme) {
                        manager.filter = filter
                        manager.selection = 0
                    }
                    .agentId("extensions-filter-\(filter.rawValue.lowercased())")
                }
            }
            .padding(EdgeInsets(top: 0, leading: 16, bottom: 10, trailing: 16))

            Divider()

            if shown.isEmpty {
                Text(installed == 0
                     ? "No extensions are installed. Put one in \(ExtensionCatalog.directory.path)."
                     : "No extension matches.",
                     color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 16, leading: 16, bottom: 16, trailing: 16))
            } else {
                ScrollView(.vertical) {
                    VStack(spacing: 8) {
                        ForEach(Array(shown.enumerated()), id: \.element.id) { index, item in
                            ExtensionCard(session: session, manager: manager, item: item,
                                          isSelected: index == selection, appearance: appearance)
                        }
                    }
                    .padding(EdgeInsets(top: 10, leading: 12, bottom: 12, trailing: 12))
                }
                .flexGrow(1)
                .flexShrink(1)
                .agentId("extensions-list")
            }
        }
        .frame(width: .pct(100))
        .flexGrow(1)
        .agentId("extension-manager")
    }

    private func chip(_ title: String, isActive: Bool, theme: Theme, action: @escaping () -> Void) -> some View {
        Text(title, color: isActive ? .primary : .secondary,
             font: isActive ? session.fonts.statusEmphasis : session.fonts.status,
             hoverFill: isActive ? .clear : theme.hover, cornerRadius: 5, onClick: action)
            .padding(EdgeInsets(top: 3, leading: 8, bottom: 3, trailing: 8))
            .background(isActive ? theme.inset : .clear)
            .cornerRadius(5)
            .cursor(.pointer)
    }
}

/// One installed extension.
private struct ExtensionCard: View {
    let session: EditorSession
    let manager: ExtensionManager
    let item: InstalledExtension
    let isSelected: Bool
    let appearance: EditorAppearance

    static let errorColor = Color(rgb24: 0xc8_4a_3a)

    /// What the status menu holds: the four states, and a way back to the
    /// global choice while this workspace has its own.
    enum Choice: Hashable { case on, off, onHere, offHere, global }

    var body: some View {
        let theme = appearance.theme
        let session = self.session
        let item = self.item
        let broken = !item.errors.isEmpty
        let confirming = manager.confirmingUninstall == item.id
        let iconSize: Float = 44 * session.windowScale.multiplier
        return HStack(alignment: .start, spacing: 12, onClick: {
            if let index = session.managedExtensions.firstIndex(where: { $0.id == item.id }) {
                self.manager.selection = index
            }
        }) {
            icon(size: iconSize, theme: theme)
            VStack(alignment: .start, spacing: 3) {
                HStack(alignment: .center, spacing: 6) {
                    Text(item.name, color: .primary, font: session.fonts.statusEmphasis, lineLimit: 1)
                        .flexShrink(1)
                    if let version = item.version {
                        Text(version, color: .muted, font: session.fonts.status, lineLimit: 1)
                    }
                    if item.name != item.id {
                        Text(item.id, color: .muted, font: session.fonts.status, lineLimit: 1)
                            .flexShrink(1)
                    }
                    Spacer()
                    if broken {
                        Text("Error", color: Self.errorColor, font: session.fonts.statusEmphasis, lineLimit: 1)
                    } else {
                        status(theme: theme)
                    }
                }
                .frame(width: .pct(100))
                if let publisher = byline {
                    Text(publisher, color: .muted, font: session.fonts.status, lineLimit: 1)
                }
                if let description = item.description {
                    Text(description, color: .secondary, font: session.fonts.status, lineLimit: 2)
                }
                if !item.provides.isEmpty {
                    Text(item.provides.joined(separator: " · "), color: .muted, font: session.fonts.status,
                         lineLimit: 1)
                }
                ForEach(item.errors, id: \.self) { error in
                    Text(error, color: Self.errorColor, font: session.fonts.status, lineLimit: 3)
                }
                if let target = item.linkTarget {
                    Text("Linked to \(target.path)", color: .muted, font: session.fonts.status, lineLimit: 1)
                }
                if confirming {
                    HStack(alignment: .center, spacing: 8) {
                        Text(item.linkTarget == nil ? "Move \(item.name) to the Trash?" : "Remove the link to \(item.name)?",
                             color: .primary, font: session.fonts.status, lineLimit: 1)
                            .flexShrink(1)
                        Spacer()
                        action("Uninstall", theme: theme, color: Self.errorColor) {
                            self.manager.confirmingUninstall = nil
                            session.uninstallExtension(item.id)
                        }
                        .agentId("extension-\(item.id)-confirm")
                        action("Cancel", theme: theme) { self.manager.confirmingUninstall = nil }
                    }
                    .padding(EdgeInsets(top: 4, leading: 0, bottom: 0, trailing: 0))
                    .frame(width: .pct(100))
                } else {
                    HStack(alignment: .center, spacing: 4) {
                        action("Log", theme: theme) { session.showExtensionLog(for: item.id) }
                        action("Folder", theme: theme) { session.openInFileManager(item.folder) }
                        Spacer()
                        action("Uninstall", theme: theme) { self.manager.confirmingUninstall = item.id }
                            .agentId("extension-\(item.id)-uninstall")
                    }
                    .padding(EdgeInsets(top: 2, leading: -8, bottom: 0, trailing: 0))
                    .frame(width: .pct(100))
                }
            }
            .flexGrow(1)
            .flexShrink(1)
        }
        .padding(EdgeInsets(top: 10, leading: 12, bottom: 8, trailing: 12))
        .background(theme.inset)
        .border(isSelected ? theme.accent : theme.border, width: 1)
        .cornerRadius(10)
        .scrollIntoView(when: isSelected)
        .agentId("extension-\(item.id)")
    }

    private var byline: String? {
        switch (item.publisher, item.email) {
        case let (publisher?, email?): "\(publisher) <\(email)>"
        case let (publisher?, nil): publisher
        case let (nil, email?): email
        case (nil, nil): nil
        }
    }

    @ViewBuilder
    private func icon(size: Float, theme: Theme) -> some View {
        if let icon = item.icon {
            Image(path: icon.path, width: .pt(size), height: .pt(size), placeholder: theme.border)
                .cornerRadius(8)
        } else {
            // A tile with the first letter, in a colour the id picks, so two
            // extensions without icons still tell apart at a glance.
            let tiles: [UInt32] = [0x8c_49_1a, 0x3d_6b_8c, 0x5f_7a_3a, 0x7a_4a_8c, 0x8c_3d_5a, 0x3a_7a_74]
            let hash = item.id.utf8.reduce(UInt32(5381)) { ($0 &* 33) ^ UInt32($1) }
            Text(String(item.name.prefix(1)).uppercased(), color: Color(rgb24: 0xff_ff_ff),
                 font: session.fonts.dialogHeading, align: .center)
                .frame(width: .pt(size), height: .pt(size))
                .background(Color(rgb24: tiles[Int(hash % UInt32(tiles.count))]))
                .cornerRadius(8)
        }
    }

    @ViewBuilder
    private func status(theme: Theme) -> some View {
        let box = statusBox()
        // The card's size, not the document's.
        if let font = session.fonts.status {
            box.font(font).agentId("extension-\(item.id)-status")
        } else {
            box.agentId("extension-\(item.id)-status")
        }
    }

    private func statusBox() -> ComboBox<Choice> {
        let session = self.session
        let id = item.id
        let state = session.extensionState(id)
        let hasWorkspace = session.extensionWorkspace != nil
        let globalOn = session.extensionEnablement.isEnabled(id, in: nil)
        var items = [ComboBoxItem("On", tag: Choice.on), ComboBoxItem("Off", tag: Choice.off)]
        if hasWorkspace {
            items += [ComboBoxItem("On in this workspace", tag: Choice.onHere),
                      ComboBoxItem("Off in this workspace", tag: Choice.offHere)]
        }
        if state.isWorkspaceChoice {
            items.append(ComboBoxItem("Use global setting (\(globalOn ? "on" : "off"))", tag: Choice.global))
        }
        let current: Choice = switch state {
        case .on: .on
        case .off: .off
        case .onInWorkspace: .onHere
        case .offInWorkspace: .offHere
        }
        return ComboBox(
            selection: Binding(get: { current }, set: { choice in
                guard choice != current else { return }
                switch choice {
                case .on: session.setExtension(id, .enable)
                case .off: session.setExtension(id, .disable)
                case .onHere: session.setExtension(id, .enableInWorkspace)
                case .offHere: session.setExtension(id, .disableInWorkspace)
                case .global: session.setExtension(id, .useGlobal)
                }
            }),
            items: items,
            width: .pt(190)
        )
    }

    private func action(_ title: String, theme: Theme, color: Color? = nil,
                        perform: @escaping () -> Void) -> some View {
        Text(title, color: color ?? .secondary, font: session.fonts.status,
             hoverFill: theme.hover, cornerRadius: 5, onClick: perform)
            .padding(EdgeInsets(top: 2, leading: 8, bottom: 2, trailing: 8))
            .cursor(.pointer)
    }
}
