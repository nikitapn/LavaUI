import Foundation
import LavaGitCore
import LavaModelRuntime
import Observation
import LavaUI

enum PreviewOption {
    case markdown
    case command(InstalledCommand)

    var id: String {
        switch self {
        case .markdown: "preview.markdown"
        case .command(let command): command.menuID
        }
    }

    var title: String {
        switch self {
        case .markdown: "Markdown"
        case .command(let command): command.command.title
        }
    }
}

@Observable
final class DocumentPreview {
    enum Content {
        case markdown(String), message(String)
        /// An agent session's chat (the Agents view). Has no source tab.
        case chat(SessionTranscript)
        /// An agent's own terminal UI (the Agents view). No source tab either.
        case terminal(AgentTerminal)
        /// A file as a revision has it — HEAD, a commit — read-only. No
        /// source tab: the working file, if there is one, is its own tab.
        case text(RevisionText)
        /// A `viewSurface` extension's view, running in the editor.
        case guestView(GuestViewPreview)
    }

    let sourceID: Int
    let optionID: String
    let title: String
    private let agentBranch: String?
    var sourceName: String
    var tabTitle: String { [title, agentBranch, sourceName].compactMap { $0 }.joined(separator: " · ") }
    var content: Content = .message("Loading preview…")
    @ObservationIgnored private var snapshot: (URL?, String)?
    @ObservationIgnored private var generation = 0

    init(source: EditorDocument, option: PreviewOption) {
        sourceID = source.id
        sourceName = source.name
        optionID = option.id
        agentBranch = nil
        if case .command(let provider) = option, provider.command.kind == .viewSurface {
            title = provider.command.title
        } else { title = "Preview" }
    }

    /// A chat tab: no source document, so nothing ever refreshes it from
    /// one — `refreshActivePreview` finds no source and leaves it alone.
    init(chat: SessionTranscript) {
        sourceID = -1
        optionID = "chat:" + chat.session.id
        title = chat.session.agent == .claude ? "Claude" : "Codex"
        agentBranch = Self.branchLabel(in: chat.session.directory)
        let name = chat.session.title
        sourceName = name.count > 40 ? String(name.prefix(39)) + "…" : name
        content = .chat(chat)
    }

    /// An agent's terminal tab. No source, like a chat tab.
    init(terminal: AgentTerminal, title: String, name: String) {
        sourceID = -1
        optionID = "terminal:" + terminal.agent.id.uuidString
        self.title = title
        sourceName = name
        agentBranch = terminal.session.workingDirectory.flatMap { Self.branchLabel(in: $0) }
        content = .terminal(terminal)
    }

    /// A read-only tab of `text`: "HEAD · a.txt". `key` names what it shows,
    /// so asking for the same revision of the same file again finds it.
    init(revision text: RevisionText, label: String, key: String) {
        sourceID = -1
        optionID = "revision:" + key
        title = label
        sourceName = text.url.lastPathComponent
        agentBranch = nil
        content = .text(text)
    }

    private static func branchLabel(in directory: URL) -> String? {
        guard let repository = GitRepository.containing(directory) else { return nil }
        return (try? repository.branch()) ?? "Detached HEAD"
    }

    func invalidate() {
        generation &+= 1
        snapshot = nil
    }

    /// The extension serving this preview, when it is a running WASM view.
    var guestExtensionID: String? {
        guard case .guestView(let running) = content else { return nil }
        return running.extensionID
    }

    /// Stops a running WASM view, and its model, so the next refresh starts
    /// it again from the module as it is on disk now. False for anything
    /// else, which the next refresh renders again anyway.
    @discardableResult
    func restartGuest() -> Bool {
        guard case .guestView(let running) = content else { return false }
        running.close()
        content = .message("Reloading…")
        invalidate()
        return true
    }

    func refresh(
        source: EditorDocument,
        option: PreviewOption?,
        workspaceRoot: String = "",
        workspaceExtensions: (any WorkspaceExtensions)? = nil,
        log: ExtensionLogSink? = nil,
        actions: (@Sendable (String, ModelEditorAction) -> Void)? = nil
    ) {
        if sourceName != source.name { sourceName = source.name }
        guard let option else {
            invalidate()
            content = .message("This preview is unavailable for the current file.")
            return
        }
        if let snapshot, snapshot.0 == source.url, snapshot.1 == source.text { return }
        snapshot = (source.url, source.text)
        generation &+= 1
        switch option {
        case .markdown:
            content = .markdown(source.text)
        case .command(let provider):
            guard source.text.utf8.count <= SelectionExtension.limit else {
                content = .message("Extension previews support documents up to 8 MiB.")
                return
            }
            guard provider.command.kind == .viewSurface else { return }
            // The view keeps running as the document changes, and is
            // handed the new text: its state stays.
            let view: GuestViewPreview
            if case .guestView(let running) = content {
                view = running
            } else {
                let modelConfig: GuestViewPreview.ModelConfig?
                if let modelURL = provider.model, let workspaceExtensions {
                    let root = workspaceRoot.isEmpty
                        ? (source.url?.deletingLastPathComponent().path ?? FileManager.default.currentDirectoryPath)
                        : workspaceRoot
                    modelConfig = GuestViewPreview.ModelConfig(
                        extensionID: provider.extensionID,
                        instanceKey: "\(provider.command.id):\(sourceID)",
                        module: modelURL,
                        workspaceRoot: root,
                        runtime: workspaceExtensions
                    )
                } else {
                    modelConfig = nil
                }
                let extensionID = provider.extensionID
                var onEditorAction: (@Sendable (ModelEditorAction) -> Void)?
                if let actions {
                    onEditorAction = { action in actions(extensionID, action) }
                }
                view = GuestViewPreview(module: provider.library, model: modelConfig,
                                        extensionID: extensionID, log: log, onEditorAction: onEditorAction)
                content = .guestView(view)
            }
            view.setDocument(path: source.url?.path ?? "", text: source.text)
        }
    }
}

extension EditorSession {
    func previewOptions(for source: EditorDocument) -> [PreviewOption] {
        guard source.preview == nil else { return [] }
        var options: [PreviewOption] = source.language == .markdown ? [.markdown] : []
        for provider in extensions.commands where provider.command.kind == .viewSurface
            && provider.command.matches(language: source.language.rawValue, url: source.url) {
            options.append(.command(provider))
        }
        return options
    }

    func openPreview(of index: Int, using option: PreviewOption) {
        loadIfNeeded(index)
        let source = documents[index]
        guard source.isLoaded else { notice = source.loadError; return }
        keepTabOpen(index)
        if let existing = documents.firstIndex(where: {
            $0.preview?.sourceID == source.id && $0.preview?.optionID == option.id
        }) {
            documents[existing].preview?.invalidate()
            activate(existing)
            refreshActivePreview()
        } else {
            let preview = DocumentPreview(source: source, option: option)
            documents.append(EditorDocument(id: takeID(), url: nil, text: "", preview: preview))
            activate(documents.count - 1)
        }
    }

    func openPreviewToSide(of index: Int, using option: PreviewOption) {
        loadIfNeeded(index)
        let source = documents[index]
        guard source.isLoaded else { notice = source.loadError; return }
        keepTabOpen(index)
        activate(index)
        if let existing = sidePreview, existing.sourceID == source.id, existing.optionID == option.id {
            existing.invalidate()
        } else {
            sidePreview = DocumentPreview(source: source, option: option)
        }
        refreshActivePreview()
    }

    func closeSidePreview() {
        guard sidePreview != nil else { return }
        sidePreview = nil
        refreshActivePreview()
    }

    func refreshActivePreview() {
        let root = project?.tree.root.path ?? workspaceURL?.deletingLastPathComponent().path ?? ""
        func refresh(_ preview: DocumentPreview) -> Bool {
            guard let source = documents.first(where: { $0.id == preview.sourceID }) else { return false }
            let option = previewOptions(for: source).first { $0.id == preview.optionID }
            preview.refresh(source: source, option: option, workspaceRoot: root,
                            workspaceExtensions: workspaceExtensions, log: extensionLog.sink,
                            actions: extensionActionHandler)
            return true
        }
        if let side = sidePreview, documents.indices.contains(activeIndex) {
            let activeDoc = documents[activeIndex]
            if activeDoc.preview == nil, activeDoc.isLoaded, activeDoc.id != side.sourceID {
                let options = previewOptions(for: activeDoc)
                if let option = options.first(where: { $0.id == side.optionID }) ?? options.first {
                    sidePreview = DocumentPreview(source: activeDoc, option: option)
                }
            }
        }
        if let side = sidePreview, !refresh(side) {
            sidePreview = nil
        }
        guard documents.indices.contains(activeIndex) else { return }
        if let preview = documents[activeIndex].preview {
            _ = refresh(preview)
            return
        }
        // Editing a source document keeps any open WASM guest preview tab of
        // that document in sync immediately (no stale text on tab switch).
        let activeID = documents[activeIndex].id
        for doc in documents {
            guard let preview = doc.preview, preview.sourceID == activeID,
                  case .guestView = preview.content else { continue }
            _ = refresh(preview)
        }
    }
}

/// What a revision tab shows: the text, the path it is the text of (which
/// picks the colours), and an editor of its own so its scroll and selection
/// are not the document's.
final class RevisionText {
    let text: String
    let url: URL
    let controller = EditorController()

    init(text: String, url: URL) {
        self.text = text
        self.url = url
    }
}
