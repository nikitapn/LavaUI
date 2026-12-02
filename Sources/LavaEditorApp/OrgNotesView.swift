import LavaUI

struct OrgNotesView: View {
    let session: EditorSession
    let picker: OrgNotesPicker
    let appearance: EditorAppearance

    static func style(_ session: EditorSession, _ picker: OrgNotesPicker, _ theme: Theme) -> OverlayStyle {
        var style = OverlayStyle(background: theme.panel, border: theme.border, cornerRadius: 12, padding: 0, modal: true)
        style.onKey = { event in
            switch event.key {
            case KeyCode.escape: session.closeNotes()
            case KeyCode.g where event.control: session.closeNotes()
            case KeyCode.enter: picker.choose(picker.selection, session: session)
            case KeyCode.up: picker.selection = max(0, picker.selection - 1)
            case KeyCode.down: picker.selection = max(0, min(picker.count - 1, picker.selection + 1))
            default: return false
            }
            return true
        }
        if picker.action == .backlinks, session.vimEnabled {
            style.onUnfocusedText = { key in
                picker.closeChord.append(key)
                if picker.closeChord == " rb" { session.closeNotes() }
                else if !" rb".hasPrefix(picker.closeChord) { picker.closeChord = key == " " ? " " : "" }
            }
        }
        return style
    }

    var body: some View {
        let theme = appearance.theme
        return VStack(spacing: 4) {
            Text("\(picker.action.rawValue) · \(picker.profile.name)", font: session.fonts.tab)
            if picker.action != .follow && picker.action != .backlinks && picker.action != .random {
                TextField(text: Binding(get: { picker.query }, set: {
                    if $0 != picker.query { picker.query = $0; picker.load(session: session) }
                }), placeholder: picker.action == .search ? "Text in saved notes" : "Note title", font: session.fonts.tab)
                .focused(Binding(get: { picker.focused }, set: { picker.focused = $0 }))
                .agentId("notes-query")
            }
            if !picker.message.isEmpty {
                Text(picker.message, color: .muted, font: session.fonts.status)
            }
            ScrollView(.vertical) {
                VStack(spacing: 2) {
                    ForEach(Array(0..<picker.count), id: \.self) { index in
                        let hit = picker.hits.indices.contains(index) ? picker.hits[index] : nil
                        HStack(alignment: .center, spacing: 8, onClick: { picker.choose(index, session: session) }) {
                            Text(hit?.title ?? "Create “\(picker.query)”", font: session.fonts.tab, lineLimit: 1)
                            if let hit {
                                Text(hit.line == 0 ? hit.url.lastPathComponent : "\(hit.line) · \(hit.excerpt)",
                                     color: .muted, font: session.fonts.status, lineLimit: 1).flexShrink(1)
                            }
                            Spacer()
                        }
                        .padding(5)
                        .background(index == picker.selection ? theme.selectionFill : .clear)
                        .hoverBackground(theme.hover)
                        .cursor(.pointer)
                        .scrollIntoView(when: index == picker.selection)
                    }
                }
            }.flexGrow(0).flexShrink(1)
        }.padding(10).flexShrink(1)
    }
}
