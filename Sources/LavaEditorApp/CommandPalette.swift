import Foundation
import LavaExtensionProtocol
import LavaTerminal
import LavaUI
import Observation

/// A minibuffer for menu commands or open buffers, narrowed as you type.
///
/// The commands are the menu's own items, read from the bar built afresh
/// when the palette opens, so what is offered and whether it can run are the
/// menu's answers at that moment; there is no second list to keep in step.
/// An extension's commands are in the Extensions menu and come along.
@Observable
final class CommandPalette {
    /// `prompt`: an extension's model asked the user something.
    enum Mode { case commands, buffers, prompt }

    let mode: Mode
    var query = "" {
        didSet { if query != oldValue { selection = 0 } }
    }
    /// Index into `matches`.
    var selection = 0
    var fieldFocused = true
    /// Candidates in their original order.
    let commands: [MenuCommand]
    /// Ids run through the palette, most recent first.
    let recent: [MenuID]
    @ObservationIgnored let actions: MenuActionTable
    /// The tallest it has been laid out since it opened. See
    /// `CommandPaletteView.placement(for:)`.
    @ObservationIgnored let height = TallestHeight()

    /// Read and written by the overlay's placement, which must be
    /// `@Sendable` and runs on the main thread, during emit.
    final class TallestHeight: @unchecked Sendable {
        var value: Float = 0
    }
    /// Where the keyboard goes back to when the palette closes.
    @ObservationIgnored let returnFocus: ReturnFocus
    /// In `prompt` mode, the question and where its answer goes.
    @ObservationIgnored var prompt: ModelPrompt?

    enum ReturnFocus {
        case terminal(TerminalSession)
        case node(NodeID?)
    }

    init(mode: Mode, commands: [MenuCommand], actions: MenuActionTable = MenuActionTable(),
         recent: [MenuID] = [], returnFocus: ReturnFocus) {
        self.mode = mode
        self.commands = commands
        self.actions = actions
        self.recent = recent
        self.returnFocus = returnFocus
    }

    var matches: [MenuCommand] {
        CommandFilter.rank(commands, query: query, recent: recent)
    }

    func move(by delta: Int, in count: Int) {
        guard count > 0 else { return }
        selection = max(0, min(count - 1, selection + delta))
    }
}

/// An extension model's question (`ModelEditor.pick`, `input`) on screen:
/// answered exactly once — with nil if the palette closes, or is replaced,
/// without an answer, so the model waiting on it always hears back.
final class ModelPrompt {
    let extensionID: String
    let request: PromptRequest
    private var respond: (@Sendable (String?) -> Void)?

    init(extensionID: String, request: PromptRequest, respond: @escaping @Sendable (String?) -> Void) {
        self.extensionID = extensionID
        self.request = request
        self.respond = respond
    }

    var isAnswered: Bool { respond == nil }

    func answer(_ value: String?) {
        respond?(value)
        respond = nil
    }

    deinit { respond?(nil) }
}

extension EditorSession {
    static let commandPaletteID = "view.commands"
    private static let historyKey = "commandHistory"

    func toggleCommandPalette() {
        if commandPalette != nil {
            closeCommandPalette()
        } else {
            openCommandPalette()
        }
    }

    func openCommandPalette() {
        let (model, actions) = commandMenu().resolve()
        let commands = model.commands.filter {
            $0.isEnabled && $0.id.raw != Self.commandPaletteID && !Self.isListEntry($0.id.raw)
        }
        let recent = (AppSettings.value(forKey: Self.historyKey, as: [String].self) ?? []).map(MenuID.init)
        commandPalette = CommandPalette(mode: .commands, commands: commands, actions: actions,
                                        recent: recent, returnFocus: paletteReturnFocus())
    }

    func openBufferPicker() {
        if findFile.picker != nil { closeFindFile() }
        if commandPalette != nil { closeCommandPalette() }
        let buffers = documents.map { document in
            MenuCommand(id: MenuID(String(document.id)), title: document.name,
                        path: document.detail.map { [$0] } ?? [])
        }
        let picker = CommandPalette(mode: .buffers, commands: buffers, returnFocus: paletteReturnFocus())
        picker.selection = activeIndex
        commandPalette = picker
    }

    /// A model's question, from `ExtensionSettingsRelay`: shown in the
    /// palette when the user just asked something of its extension and no
    /// other question is open; otherwise answered nil, and the Extension
    /// Log says why.
    func showPrompt(_ request: PromptRequest, from extensionID: String, allowed: Bool,
                    respond: @escaping @Sendable (String?) -> Void) {
        let origin = extensionID + "/model"
        guard allowed else {
            extensionLog.sink.failure("Asked the user something without being asked for anything: refused.",
                                      from: origin)
            respond(nil)
            return
        }
        if let open = commandPalette?.prompt, !open.isAnswered {
            extensionLog.sink.failure("Asked the user something while another question is open: refused.",
                                      from: origin)
            respond(nil)
            return
        }
        guard request.items.count <= PromptRequest.maximumItems,
              Set(request.items.map(\.id)).count == request.items.count else {
            extensionLog.sink.failure("Asked the user to pick among rows whose ids repeat: refused.", from: origin)
            respond(nil)
            return
        }
        if findFile.picker != nil { closeFindFile() }
        if commandPalette != nil { closeCommandPalette() }
        let rows = request.items.map { item in
            MenuCommand(id: MenuID(item.id), title: item.label, path: item.description.map { [$0] } ?? [])
        }
        let palette = CommandPalette(mode: .prompt, commands: rows, returnFocus: paletteReturnFocus())
        palette.prompt = ModelPrompt(extensionID: extensionID, request: request, respond: respond)
        if request.kind == .input { palette.query = request.value }
        commandPalette = palette
    }

    /// The answer to the question on screen, and the palette closed.
    func answerPrompt(_ value: String?) {
        guard let prompt = commandPalette?.prompt else { return }
        prompt.answer(value)
        closeCommandPalette()
    }

    private func paletteReturnFocus() -> CommandPalette.ReturnFocus {
        for candidate in [terminal.current, activeAgentTerminal?.session] {
            if let candidate, FocusManager.isFocused(candidate.focusID) {
                return .terminal(candidate)
            }
        }
        return .node(FocusManager.focusedID)
    }

    /// Closes it and gives the keyboard back to whatever had it: the editor,
    /// a terminal, a field or a list in the sidebar.
    func closeCommandPalette() {
        guard let palette = commandPalette else { return }
        palette.prompt?.answer(nil)
        commandPalette = nil
        switch palette.returnFocus {
        case .terminal(let session):
            focusTerminal(session)
        case .node(let id):
            if let id, FocusManager.refocus(id) { return }
            controller.focus()
        }
    }

    /// Runs `command` from where the keyboard was before the palette opened —
    /// Copy copies from the editor, not from the palette's field. After the
    /// frame, so the palette is gone first: some commands open a dialog and
    /// wait for it.
    func runCommand(_ command: MenuCommand) {
        guard let palette = commandPalette else { return }
        if palette.mode == .prompt {
            answerPrompt(command.id.raw)
            return
        }
        closeCommandPalette()
        if palette.mode == .buffers {
            if let id = Int(command.id.raw), let index = documents.firstIndex(where: { $0.id == id }) {
                activateBuffer(index)
            }
            return
        }
        remember(command.id)
        let actions = palette.actions
        FrameTasks.after { actions.activate(command.id) }
    }

    private func remember(_ id: MenuID) {
        AppSettings.update([String].self, forKey: Self.historyKey) { stored in
            Array(([id.raw] + (stored ?? []).filter { $0 != id.raw }).prefix(50))
        }
    }

    /// Rows of a list in the menu — a recent file or folder — rather than
    /// commands: one per path, and a palette full of paths buries the
    /// commands. Their "Clear" items stay.
    private static func isListEntry(_ id: String) -> Bool {
        for prefix in ["file.recent.", "file.recent-folders.", "file.recent-workspaces.", "file.recent-remote."]
        where id.hasPrefix(prefix) {
            return id.dropFirst(prefix.count).allSatisfy(\.isNumber)
        }
        return false
    }
}
