import LavaProjectCore
import LavaUI

/// The window's root: the editor, and the question asked before a workspace
/// replaces a session with unsaved changes.
///
/// Which workspace is open is said in the project sidebar's header, not in a
/// bar of its own: a strip across the top would sit over the sidebar that is
/// meant to run the window's full height.
struct EditorWorkspaceWindow: View {
    let session: EditorSession
    let appearance: EditorAppearance
    let fontDialog: EditorFontDialog

    var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            LavaEditorView(session: session, appearance: appearance)
        }
        .background(appearance.theme.panel)
        .overlay(
            isPresented: Binding(get: { session.pendingWorkspace != nil }, set: { _ in }),
            placement: OverlayPlacement { context in
                let size = context.idealSize
                return OverlayFrame(x: max(0, (context.viewport.width - size.width) / 2),
                                    y: max(0, (context.viewport.height - size.height) / 2),
                                    width: size.width, height: size.height)
            },
            style: OverlayStyle(background: appearance.theme.panel, border: appearance.theme.border,
                                padding: 16, scrim: Color(r: 0, g: 0, b: 0, a: 0.35), modal: true)
        ) {
            if let opening = session.pendingWorkspace {
                VStack(width: .pt(390), spacing: 12) {
                    Text("Open \(opening.displayName)?", color: .primary)
                    Text("The current session has unsaved changes.", color: .muted)
                    HStack(alignment: .center, spacing: 8) {
                        Button("Cancel") { session.pendingWorkspace = nil }.agentId("workspace-cancel")
                        Button("Discard") { session.resolveWorkspaceOpening(save: false) }
                            .agentId("workspace-discard")
                        Button("Save All and Open") { session.resolveWorkspaceOpening(save: true) }
                            .agentId("workspace-save")
                    }
                }
            }
        }
        .overlay(
            isPresented: Binding(get: { session.project?.sourceControl.pendingDiscard.isEmpty == false },
                                 set: { if !$0 { session.project?.sourceControl.pendingDiscard = [] } }),
            placement: DiscardDialog.placement,
            style: DiscardDialog.style(session: session, theme: appearance.theme)
        ) {
            if let items = session.project?.sourceControl.pendingDiscard, !items.isEmpty {
                DiscardDialog(session: session, items: items, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { fontDialog.chooser != nil }, set: { presented in
                if !presented { fontDialog.chooser = nil }
            }),
            placement: FontChooser.placement,
            style: fontDialog.chooser?.overlayStyle(theme: appearance.theme) ?? OverlayStyle()
        ) {
            if let chooser = fontDialog.chooser { chooser }
        }
        .overlay(
            isPresented: Binding(get: { session.branchPicker != nil }, set: { presented in
                if !presented, session.branchPicker != nil { session.closeBranchPicker() }
            }),
            placement: BranchPickerView.placement,
            style: session.branchPicker.map {
                BranchPickerView.style(session: session, picker: $0, theme: appearance.theme)
            } ?? OverlayStyle()
        ) {
            if let picker = session.branchPicker {
                BranchPickerView(session: session, picker: picker, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.profileDraft != nil }, set: { _ in }),
            placement: OverlayPlacement { context in
                let width = context.idealSize.width
                let height = context.idealSize.height
                return OverlayFrame(x: (context.viewport.width - width) / 2,
                                    y: max(0, (context.viewport.height - height) * 0.42), width: width, height: height)
            },
            style: {
                var style = ProfileDialog.overlayStyle
                style.onKey = { event in
                    switch event.key {
                    case KeyCode.escape: session.finishProfileDialog()
                    case KeyCode.enter: session.saveProfileDraft()
                    default: return false
                    }
                    return true
                }
                return style
            }()
        ) {
            if let draft = session.profileDraft {
                ProfileDialog(
                    name: Binding(get: { session.profileDraft?.name ?? "" }, set: { session.profileDraft?.name = $0 }),
                    creating: draft.original == nil, detail: "A workspace with this name opens the matching editor profile.",
                    notesFolder: Binding(get: { session.profileDraft?.folder ?? "" }, set: { session.profileDraft?.folder = $0 }),
                    error: draft.error, headingFont: session.fonts.dialogHeading, bodyFont: session.fonts.tab,
                    buttonFont: session.fonts.statusEmphasis,
                    newProfile: draft.original == nil ? nil : { session.profileDraft = EditorProfileDraft() },
                    cancel: { session.finishProfileDialog() }, submit: { session.saveProfileDraft() })
                    .frame(width: .pt(420))
            }
        }
        .overlay(
            isPresented: Binding(get: { session.orgNotes != nil }, set: { if !$0 { session.closeNotes() } }),
            placement: BranchPickerView.placement,
            style: session.orgNotes.map { OrgNotesView.style(session, $0, appearance.theme) } ?? OverlayStyle()
        ) {
            if let picker = session.orgNotes { OrgNotesView(session: session, picker: picker, appearance: appearance) }
        }
        .overlay(
            isPresented: Binding(get: { session.commandPalette != nil }, set: { presented in
                if !presented, session.commandPalette != nil { session.closeCommandPalette() }
            }),
            placement: session.commandPalette.map(CommandPaletteView.placement(for:))
                ?? OverlayPlacement { _ in OverlayFrame(x: 0, y: 0, width: 1, height: 1) },
            style: session.commandPalette.map {
                CommandPaletteView.style(session: session, palette: $0, theme: appearance.theme)
            } ?? OverlayStyle()
        ) {
            if let palette = session.commandPalette {
                CommandPaletteView(session: session, palette: palette, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.extensionManager != nil }, set: { presented in
                if !presented, session.extensionManager != nil { session.closeExtensionManager() }
            }),
            placement: ExtensionManagerView.placement,
            style: session.extensionManager.map {
                ExtensionManagerView.style(session: session, manager: $0, theme: appearance.theme)
            } ?? OverlayStyle()
        ) {
            if let manager = session.extensionManager {
                ExtensionManagerView(session: session, manager: manager, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.remoteOpening != nil }, set: { presented in
                if !presented, session.remoteOpening != nil { session.closeRemoteFolderPrompt() }
            }),
            placement: session.remoteOpening.map(RemoteOpenView.placement(for:))
                ?? OverlayPlacement { _ in OverlayFrame(x: 0, y: 0, width: 1, height: 1) },
            style: session.remoteOpening.map {
                RemoteOpenView.style(session: session, opening: $0, theme: appearance.theme)
            } ?? OverlayStyle()
        ) {
            if let opening = session.remoteOpening {
                RemoteOpenView(session: session, opening: opening, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.findFile.picker != nil }, set: { presented in
                if !presented { session.closeFindFile() }
            }),
            placement: session.findFile.picker.map(FindFileView.placement(for:))
                ?? OverlayPlacement { _ in OverlayFrame(x: 0, y: 0, width: 1, height: 1) },
            style: session.findFile.picker.map {
                FindFileView.style(session: session, picker: $0, theme: appearance.theme)
            } ?? OverlayStyle()
        ) {
            if let picker = session.findFile.picker {
                FindFileView(session: session, picker: picker, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.agentLaunch != nil }, set: { presented in
                if !presented { session.cancelAgentLaunch() }
            }),
            placement: AgentLaunchView.placement,
            style: AgentLaunchView.style(session: session, theme: appearance.theme)
        ) {
            if let launch = session.agentLaunch {
                AgentLaunchView(session: session, launch: launch, appearance: appearance)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.deletedDocument != nil }, set: { presented in
                if !presented { session.keepDeletedDocument() }
            }),
            placement: DeletedFileDialog.placement,
            style: DeletedFileDialog.style(session: session, theme: appearance.theme)
        ) {
            if let document = session.deletedDocument {
                DeletedFileDialog(session: session, document: document)
            }
        }
        .overlay(
            isPresented: Binding(get: { session.pendingExit != nil }, set: { presented in
                if !presented { session.cancelPendingExit() }
            }),
            placement: UnsavedExitDialog.placement,
            style: UnsavedExitDialog.style(session: session, theme: appearance.theme)
        ) {
            if let action = session.pendingExit {
                UnsavedExitDialog(session: session, action: action, appearance: appearance)
            }
        }
    }
}

/// Asked before discarding a file's changes — the one action in Source
/// Control that loses work. A dialog over the window rather than a card in
/// the panel, which pushed the list down under the pointer that had just
/// clicked it: modal, so nothing behind it takes a click until it is
/// answered. Enter discards, as Delete then Enter always has from the list;
/// Escape cancels.
struct DiscardDialog: View {
    let session: EditorSession
    let items: [SourceControlList.Item]
    let appearance: EditorAppearance

    static let placement = OverlayPlacement { context in
        let size = context.idealSize
        return OverlayFrame(x: max(0, (context.viewport.width - size.width) / 2),
                            y: max(0, (context.viewport.height - size.height) / 2),
                            width: size.width, height: size.height)
    }

    static func style(session: EditorSession, theme: Theme) -> OverlayStyle {
        var style = OverlayStyle(background: theme.panel, border: theme.border,
                                 padding: 16, scrim: Color(r: 0, g: 0, b: 0, a: 0.35), modal: true)
        style.onKey = { event in
            switch event.key {
            case KeyCode.enter: session.confirmDiscard()
            case KeyCode.escape: session.project?.sourceControl.pendingDiscard = []
            default: return false
            }
            return true
        }
        return style
    }

    var body: some View {
        let session = self.session
        let untracked = items.filter(\.isUntracked).count
        let tracked = items.count - untracked
        let title: String, detail: String
        if items.count == 1, let item = items.first {
            title = untracked == 1 ? "Move \(item.name) to the Trash?" : "Discard the changes to \(item.name)?"
            detail = untracked == 1
                ? "It is not tracked, so git cannot bring it back. It can still be restored from the Trash."
                : "They are not staged, so git cannot bring them back."
        } else {
            title = untracked == 0 ? "Discard the changes to \(items.count) files?"
                : tracked == 0 ? "Move \(items.count) files to the Trash?"
                : "Discard the changes to \(items.count) files?"
            var parts: [String] = []
            if tracked > 0 { parts.append("The changes are not staged, so git cannot bring them back.") }
            if untracked > 0 {
                parts.append(untracked == items.count
                    ? "They are not tracked; they can still be restored from the Trash."
                    : "\(untracked) of them are not tracked and go to the Trash, where they can be restored.")
            }
            detail = parts.joined(separator: " ")
        }
        return VStack(width: .pt(400), spacing: 12) {
            Text(title, color: .primary, font: session.fonts.tabSelected)
            Text(detail, color: .muted, font: session.fonts.status)
            HStack(alignment: .center, spacing: 8) {
                Spacer()
                Button("Cancel") { session.project?.sourceControl.pendingDiscard = [] }
                    .agentId("scm-discard-cancel")
                Button(tracked == 0 ? "Move to Trash" : "Discard") { session.confirmDiscard() }
                    .agentId("scm-discard-confirm")
            }
        }
        .agentId("scm-discard-dialog")
    }
}

/// Shown when an open file is deleted outside the editor. Modal, so the user
/// explicitly chooses to keep the buffer (saving later treats it as Save As)
/// or close the tab; Escape and Enter keep the tab so nothing is lost by
/// accident.
struct DeletedFileDialog: View {
    let session: EditorSession
    let document: EditorDocument

    static let placement = OverlayPlacement { context in
        let size = context.idealSize
        return OverlayFrame(x: max(0, (context.viewport.width - size.width) / 2),
                            y: max(0, (context.viewport.height - size.height) / 2),
                            width: size.width, height: size.height)
    }

    static func style(session: EditorSession, theme: Theme) -> OverlayStyle {
        var style = OverlayStyle(background: theme.panel, border: theme.border,
                                 padding: 16, scrim: Color(r: 0, g: 0, b: 0, a: 0.35), modal: true)
        style.onKey = { event in
            switch event.key {
            case KeyCode.escape, KeyCode.enter:
                session.keepDeletedDocument()
            default:
                return false
            }
            return true
        }
        return style
    }

    var body: some View {
        let session = self.session
        let detail = document.isModified
            ? "This file was removed outside the editor and has unsaved changes. Keep the tab to save it as a new file, or close it."
            : "This file was removed outside the editor. Keep the tab to save it as a new file, or close it."
        return VStack(width: .pt(420), spacing: 12) {
            Text("\(document.name) was deleted on disk.", color: .primary, font: session.fonts.tabSelected)
            if let path = document.url?.path {
                Text(path, color: .muted, font: session.fonts.status, lineLimit: 1)
            }
            Text(detail, color: .muted, font: session.fonts.status)
            HStack(alignment: .center, spacing: 8) {
                Spacer()
                Button("Close Tab") { session.closeDeletedDocument() }
                    .agentId("deleted-file-close")
                Button("Keep Tab") { session.keepDeletedDocument() }
                    .agentId("deleted-file-keep")
            }
        }
        .agentId("deleted-file-dialog")
    }
}

/// Asked when closing or reloading the window while buffers have unsaved
/// edits. Lists the modified files and lets the user save all, continue
/// without saving, or cancel.
struct UnsavedExitDialog: View {
    let session: EditorSession
    let action: PendingExit
    let appearance: EditorAppearance

    static let placement = OverlayPlacement { context in
        let size = context.idealSize
        return OverlayFrame(x: max(0, (context.viewport.width - size.width) / 2),
                            y: max(0, (context.viewport.height - size.height) / 2),
                            width: size.width, height: size.height)
    }

    static func style(session: EditorSession, theme: Theme) -> OverlayStyle {
        var style = OverlayStyle(background: theme.panel, border: theme.border,
                                 padding: 16, scrim: Color(r: 0, g: 0, b: 0, a: 0.35), modal: true)
        style.onKey = { event in
            switch event.key {
            case KeyCode.escape:
                session.cancelPendingExit()
            default:
                return false
            }
            return true
        }
        return style
    }

    var body: some View {
        let session = self.session
        let theme = appearance.theme
        let modified = session.modifiedDocuments
        let shown = Array(modified.prefix(8))
        let overflow = max(0, modified.count - shown.count)
        let title = action == .reload
            ? "Save changes before reloading the window?"
            : "Save changes before exiting?"
        let detail = modified.count == 1
            ? "The following file has unsaved changes. Save all buffers, continue without saving, or cancel."
            : "The following \(modified.count) files have unsaved changes. Save all buffers, continue without saving, or cancel."
        return VStack(width: .pt(440), spacing: 12) {
            Text(title, color: .primary, font: session.fonts.tabSelected)
            Text(detail, color: .muted, font: session.fonts.status)
            if !shown.isEmpty {
                VStack(spacing: 4) {
                    ForEach(shown, id: \.id) { document in
                        HStack(alignment: .center, spacing: 8) {
                            Text(document.name, color: .primary, font: session.fonts.tab, lineLimit: 1)
                                .flexShrink(0)
                            if let folder = document.detail {
                                Text(folder, color: .muted, font: session.fonts.status, lineLimit: 1)
                                    .flexShrink(1)
                            }
                        }
                    }
                    if overflow > 0 {
                        Text("… and \(overflow) more", color: .muted, font: session.fonts.status, lineLimit: 1)
                    }
                }
                .padding(8)
                .background(theme.inset)
                .cornerRadius(6)
            }
            HStack(alignment: .center, spacing: 8) {
                Button(action == .reload ? "Continue Reload" : "Continue Exit") {
                    session.resolvePendingExit(save: false)
                }
                .agentId("exit-continue")
                Spacer()
                Button("Cancel") { session.cancelPendingExit() }
                    .agentId("exit-cancel")
                Button("Save All") { session.resolvePendingExit(save: true) }
                    .agentId("exit-save-all")
            }
        }
        .agentId("unsaved-exit-dialog")
    }
}
