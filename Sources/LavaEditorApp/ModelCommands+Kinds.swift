import Foundation
import LavaExtensionProtocol

/// The three document-oriented command kinds served by a `model.wasm`:
/// `command`, `selectionEdit`, and `documentActions`.
extension ModelCommands {
    /// `"kind": "command"`, 30 seconds.
    func command(_ installed: InstalledCommand, context: CommandExtension.Context,
                 root: String) throws -> CommandExtension.Outcome {
        let text = context.text ?? ""
        func byte(_ character: Int) -> Int {
            guard context.text != nil else { return 0 }
            let index = text.index(text.startIndex, offsetBy: max(0, character), limitedBy: text.endIndex)
                ?? text.endIndex
            return text.utf8.distance(from: text.startIndex, to: index)
        }
        let wire = CommandContext(
            hasDocument: context.text != nil, documentID: UInt64(context.documentID),
            revision: UInt64(context.revision), path: context.path, language: context.language,
            projectRoot: context.projectRoot, text: text, selectionStart: byte(context.selection.lowerBound),
            selectionEnd: byte(context.selection.upperBound), caret: byte(context.caret))
        let result = try answer(installed, .command(commandID: installed.command.id, context: wire),
                                root: root, timeout: 30)
        var outcome = CommandExtension.Outcome()
        if let edits = result.edits, !edits.isEmpty {
            guard context.text != nil, let edited = TextEdit.apply(edits, to: text, limit: SelectionExtension.limit) else {
                throw Failure(message: "Its edits overlap, are out of order or reach outside the document.")
            }
            outcome.edited = (context.documentID, context.revision, edited)
        }
        outcome.message = result.message.map { String($0.prefix(2_000)) }
        outcome.diagnostics = (result.diagnostics ?? []).prefix(4_096).map { file in
            (file.path, Array(file.diagnostics.prefix(10_000)))
        }
        return outcome
    }

    /// `"kind": "selectionEdit"`: the selection's replacement.
    func selectionEdit(_ installed: InstalledCommand, text: String, document: Int, revision: Int,
                       startByte: Int, root: String) throws -> String {
        let selection = SelectionSnapshot(
            documentID: UInt64(document), revision: UInt64(revision), start: startByte, text: text)
        let result = try answer(installed, .selectionEdit(commandID: installed.command.id, selection: selection),
                                root: root, timeout: 15)
        guard let edits = result.edits, !edits.isEmpty else { throw Failure(message: "Formatter submitted no edit.") }
        guard let replaced = TextEdit.apply(edits, to: text, base: startByte, limit: SelectionExtension.limit) else {
            throw Failure(message: "Its edits overlap, are out of order or reach outside the selection.")
        }
        return replaced
    }

    /// `"kind": "documentActions"`: discovery when `action` is empty, else
    /// that action run.
    func documentActions(_ provider: InstalledCommand, path: String, text: String, action: String,
                         root: String) throws -> LineActionReply {
        let document = ActionDocument(path: path, text: text)
        let invocation: EditorInvocation = action.isEmpty
            ? .discoverActions(commandID: provider.command.id, document: document)
            : .runAction(commandID: provider.command.id, document: document, actionID: action)
        let result = try answer(provider, invocation, root: root, timeout: action.isEmpty ? 10 : 600)
        var reply = LineActionReply()
        guard action.isEmpty else {
            reply.message = String((result.message ?? "").prefix(8192))
            return reply
        }
        let lines = text.utf8.reduce(1) { $1 == 10 ? $0 + 1 : $0 }
        let actions = result.lineActions ?? []
        guard actions.count <= 16384, actions.allSatisfy({
            $0.line >= 0 && $0.line < lines && !$0.id.isEmpty && $0.id.utf8.count <= 1024
                && ($0.gutterPlay || !$0.hint.isEmpty) && $0.hint.utf8.count <= 256
                && !$0.hint.contains(where: \.isNewline)
        }) else { throw Failure(message: "It answered with line actions the editor will not show.") }
        reply.actions = actions
        if let files = result.diagnostics {
            reply.diagnostics = Array(files.flatMap(\.diagnostics).prefix(10_000))
        }
        return reply
    }

    private func answer(_ installed: InstalledCommand, _ invocation: EditorInvocation, root: String,
                        timeout: Double) throws -> InvocationResult {
        let result = try invoke(installed, invocation, root: root, timeout: timeout)
        if let error = result.error { throw Failure(message: error) }
        return result
    }
}
