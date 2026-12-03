import LavaUI

/// File → Open Remote Folder…, as a minibuffer like the command palette's:
/// `host:/path` typed along the bottom of the window, the recent remote
/// folders under it, and a line saying what the new window is doing. Enter
/// opens, Up/Down choose, Tab puts the chosen one in the field, Escape or
/// Ctrl+G closes — which leaves a window already starting to carry on.
struct RemoteOpenView: View {
    let session: EditorSession
    let opening: RemoteOpening
    let appearance: EditorAppearance

    static func placement(for opening: RemoteOpening) -> OverlayPlacement {
        let tallest = opening.height
        return OverlayPlacement { context in
            let cap = max(80, context.viewport.height * 0.45)
            let height = min(cap, max(tallest.value, context.idealSize.height))
            tallest.value = height
            return OverlayFrame(x: 0, y: context.viewport.height - height,
                                width: context.viewport.width, height: height)
        }
    }

    static func style(session: EditorSession, opening: RemoteOpening, theme: Theme) -> OverlayStyle {
        var style = OverlayStyle(background: theme.panel, border: theme.border, cornerRadius: 0,
                                 padding: 0, modal: true)
        style.onKey = { event in
            switch event.key {
            case KeyCode.escape:
                session.closeRemoteFolderPrompt()
            case KeyCode.g where event.control:
                session.closeRemoteFolderPrompt()
            case KeyCode.enter:
                session.openChosenRemoteFolder()
            case KeyCode.up,
                 KeyCode.p where event.control:
                opening.move(by: -1)
            case KeyCode.down,
                 KeyCode.n where event.control:
                opening.move(by: 1)
            case KeyCode.tab:
                let matches = opening.matches
                guard opening.selection < matches.count else { return true }
                opening.query = matches[opening.selection].label
            default:
                return false
            }
            return true
        }
        style.onUnfocusedText = { character in
            guard !character.isNewline else { return }
            opening.query += String(character)
            opening.fieldFocused = true
        }
        return style
    }

    var body: some View {
        let theme = appearance.theme
        let matches = opening.matches
        let selection = min(opening.selection, max(0, matches.count - 1))
        let opening = self.opening
        return VStack(spacing: 0) {
            HStack(alignment: .center, spacing: 8) {
                Text("Remote", color: theme.accent, font: session.fonts.tab, lineLimit: 1)
                TextField(
                    text: Binding(get: { opening.query }, set: { opening.query = $0 }),
                    placeholder: "devbox:~/project — an ssh destination and a folder there",
                    font: session.fonts.tab,
                    focusRing: FocusRingStyle.none, restingOutline: false
                )
                .focused(Binding(get: { opening.fieldFocused }, set: { opening.fieldFocused = $0 }))
                .flexGrow(1)
                .agentId("remote-field")
            }
            .padding(EdgeInsets(top: 6, leading: 12, bottom: 6, trailing: 12))

            if let line = opening.failure ?? opening.progress {
                Text(line, color: opening.failure != nil ? theme.accent : .muted,
                     font: session.fonts.status, lineLimit: 2)
                    .padding(EdgeInsets(top: 0, leading: 12, bottom: 6, trailing: 12))
                    .agentId("remote-status")
            }

            if matches.isEmpty {
                Text(opening.recent.isEmpty
                     ? "It opens in a new window. The host needs ssh with your keys or agent, and runs the editor's own host there."
                     : "No recent remote folder matches “\(opening.query)”.",
                     color: .muted, font: session.fonts.status, lineLimit: 2)
                    .padding(EdgeInsets(top: 4, leading: 12, bottom: 8, trailing: 12))
            } else {
                ScrollView(.vertical) {
                    VStack(spacing: 0) {
                        ForEach(Array(matches.enumerated()), id: \.offset) { index, folder in
                            self.row(folder, index: index, isSelected: index == selection, theme: theme)
                        }
                    }
                    .padding(EdgeInsets(top: 0, leading: 4, bottom: 4, trailing: 4))
                }
                .flexGrow(0)
                .flexShrink(1)
                .agentId("remote-rows")
            }
        }
        .frame(width: .pct(100))
        .flexShrink(1)
        .agentId("remote-open")
    }

    private func row(_ folder: RemoteFolder, index: Int, isSelected: Bool, theme: Theme) -> some View {
        let session = self.session
        return HStack(alignment: .center, spacing: 10, onClick: { session.openRemoteFolder(folder) }) {
            Text(folder.name, color: .primary, font: session.fonts.tab, lineLimit: 1)
                .flexShrink(1)
            Text(folder.label, color: .muted, font: session.fonts.status, lineLimit: 1)
                .flexShrink(1)
            Spacer()
        }
        .padding(EdgeInsets(top: 4, leading: 8, bottom: 4, trailing: 8))
        .background(isSelected ? theme.selectionFill : .clear)
        .hoverBackground(isSelected ? theme.selectionFill : theme.hover)
        .hoverSnap()
        .cornerRadius(6)
        .cursor(.pointer)
        .scrollIntoView(when: isSelected)
        .agentId("remote-row-\(index)")
    }
}
