/// A profile name form shared by applications. The host owns the draft,
/// validation, and any collection-specific settings.
public struct ProfileDialog: View {
    @State private var nameFocused = true
    private let name: Binding<String>
    private let notesFolder: Binding<String>?
    private let creating: Bool
    private let detail: String
    private let error: String?
    private let headingFont: UIFont?
    private let bodyFont: UIFont?
    private let buttonFont: UIFont?
    private let newProfile: (() -> Void)?
    private let cancel: () -> Void
    private let submit: () -> Void

    public init(name: Binding<String>, creating: Bool = true, detail: String,
                notesFolder: Binding<String>? = nil, error: String? = nil,
                headingFont: UIFont? = nil, bodyFont: UIFont? = nil, buttonFont: UIFont? = nil,
                newProfile: (() -> Void)? = nil, cancel: @escaping () -> Void, submit: @escaping () -> Void) {
        self.name = name
        self.creating = creating
        self.detail = detail
        self.notesFolder = notesFolder
        self.error = error
        self.headingFont = headingFont
        self.bodyFont = bodyFont
        self.buttonFont = buttonFont
        self.newProfile = newProfile
        self.cancel = cancel
        self.submit = submit
    }

    private static var card: Color { Theme.current == .paper ? Color(rgb24: 0xf9_f4_ed) : Theme.current.background }
    private static var divider: Color { Theme.current.textPrimary.opacity(0.16) }

    public static var overlayStyle: OverlayStyle {
        OverlayStyle(background: card, border: divider, cornerRadius: 24, padding: 22,
                     scrim: Theme.current.textPrimary.opacity(0.18), modal: true)
    }

    public var body: some View {
        let theme = Theme.current
        return VStack(padding: 0, spacing: 0) {
            HStack(padding: 0, alignment: .start, spacing: 14) {
                Icon([.path("M19 21v-2a4 4 0 0 0-4-4H9a4 4 0 0 0-4 4v2M12 11a4 4 0 1 0 0-8 4 4 0 0 0 0 8Z")],
                     size: 18, color: theme.textPrimary, strokeWidth: 2.25, box: 40)
                    .background(theme == .paper ? Color(rgb24: 0xff_e1_d0) : theme.selectionFill).cornerRadius(20)
                VStack(flexGrow: 1, padding: 0, spacing: 6) {
                    Text(creating ? "New profile" : "Edit profile", color: theme.textPrimary, font: headingFont)
                    Text(detail, color: theme.textSecondary, font: bodyFont)
                }.flexShrink(1)
                .padding(EdgeInsets(top: 2, leading: 0, bottom: 0, trailing: 0))
            }
            field(name, placeholder: "Work, Home, …", focus: true, id: "profile-name")
                .padding(.top, 16)
            if let notesFolder {
                VStack(padding: 0, spacing: 4) {
                    Text("Notes folder", color: theme.textSecondary, font: bodyFont)
                    field(notesFolder, placeholder: "Default for this profile", focus: false, id: "profile-folder")
                }.padding(.top, 12)
            }
            if let error { Text(error, color: theme.accent, font: bodyFont).padding(.top, 8) }
            HStack(padding: 0, alignment: .center, spacing: 8) {
                if let newProfile {
                    button("New profile…", id: "profile-new") {
                        newProfile()
                        nameFocused = true
                    }
                }
                Spacer()
                button("Cancel", id: "profile-cancel", action: cancel)
                button(creating ? "Create" : "Save", id: creating ? "create-profile" : "save-profile",
                       prominent: true, action: submit)
            }.padding(.top, 20)
        }
    }

    @ViewBuilder
    private func field(_ text: Binding<String>, placeholder: String, focus: Bool, id: String) -> some View {
        // Style the text leaf before focus registration wraps it, so its own
        // focus ring follows the full padded, rounded field.
        let input = TextField(text: text, placeholder: placeholder, font: bodyFont, autoFocus: focus,
                              selectionOnFocus: .all, onSubmit: submit)
            .padding(EdgeInsets(top: 4, leading: 10, bottom: 4, trailing: 10))
            .background(Theme.current == .paper ? Color(rgb24: 0xee_e7_db) : Theme.current.inset)
            .border(Self.divider).cornerRadius(12)
            .agentId(id)
        if focus { input.focused($nameFocused) } else { input }
    }

    private func button(_ title: String, id: String, prominent: Bool = false, action: @escaping () -> Void) -> some View {
        let theme = Theme.current
        return Text(title, color: prominent ? theme.background : theme.textPrimary, font: buttonFont,
                    hoverFill: prominent ? theme.accent.opacity(0.85) : theme.selectionFill, onClick: action)
            .padding(EdgeInsets(top: 6, leading: 16, bottom: 6, trailing: 16))
            .background(prominent ? theme.accent : Self.card)
            .border(prominent ? theme.accent : theme.accent.opacity(0.6)).cornerRadius(15)
            .cursor(.pointer).agentId(id)
    }
}
