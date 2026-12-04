import Foundation
import LavaExtensionProtocol
import LavaProjectCore
import LavaUI

/// The `fileDecorations` extensions' marks on the Explorer's rows: what each
/// provider last said, by provider, and asking them again.
///
/// Asked when a folder opens, whenever git's status is read again — which
/// follows the folder watch, so a save, a checkout or a build that wrote
/// files — when the model says its marks changed (a language server's
/// diagnostics arriving), and after extensions reload. One question per
/// provider at a time; one asked meanwhile is asked once more after.
final class DecorationProviders {
    /// What each answered, as tree paths.
    var answers: [String: [FileDecoration]] = [:]
    var asking: Set<String> = []
    var again: Set<String> = []
    /// The folder the answers are about.
    var root: String?
}

extension EditorSession {
    private var decorationCommands: [InstalledCommand] {
        extensions.commands.filter { $0.command.kind == .fileDecorations }
    }

    /// Asks every provider — or only `key`'s — for its marks.
    func refreshDecorations(only key: String? = nil) {
        guard let project, let commands = modelCommands else { return }
        let root = project.tree.root.path
        let providers = decorationProviders
        if providers.root != root {
            providers.root = root
            providers.answers.removeAll()
            providers.again.removeAll()
            project.extensionMarks = ProjectDecorations()
        }
        for installed in decorationCommands where key == nil || installed.sidebarKey == key {
            ask(installed, root: root, commands: commands)
        }
    }

    private func ask(_ installed: InstalledCommand, root: String, commands: ModelCommands) {
        let key = installed.sidebarKey
        let providers = decorationProviders
        guard providers.asking.insert(key).inserted else {
            providers.again.insert(key)
            return
        }
        let invocation = EditorInvocation.decorations(commandID: installed.command.id, context: sectionContext)
        let owner = DecorationSessionRef(self), log = extensionLog.sink
        DispatchQueue.global(qos: .utility).async {
            let answer = Result { try commands.invoke(installed, invocation, root: root, timeout: 15) }
            MainQueue.async {
                guard let session = owner.session else { return }
                let providers = session.decorationProviders
                providers.asking.remove(key)
                // About another folder: the session moved on while it ran.
                guard providers.root == root else { return }
                switch answer {
                case .success(let result) where result.error == nil:
                    providers.answers[key] = (result.fileDecorations ?? []).compactMap { mark in
                        guard let path = ProjectDecorations.relativePath(mark.path, root: root) else { return nil }
                        var mark = mark
                        mark.path = path
                        return mark
                    }
                case .success(let result):
                    log.failure("\(installed.command.title): \(result.error ?? "")", from: installed.extensionID + "/model")
                case .failure(let error):
                    log.failure("\(installed.command.title): \(error.localizedDescription)",
                                from: installed.extensionID + "/model")
                }
                session.mergeDecorations()
                if providers.again.remove(key) != nil { session.ask(installed, root: root, commands: commands) }
            }
        }
    }

    /// The answers of the providers still installed, in catalog order —
    /// the order their badges are drawn in.
    func mergeDecorations() {
        guard let project else { return }
        let installed = decorationCommands.map(\.sidebarKey)
        let providers = decorationProviders
        for key in providers.answers.keys where !installed.contains(key) { providers.answers[key] = nil }
        let merged = ProjectDecorations(providers: installed.compactMap { providers.answers[$0] })
        if project.extensionMarks != merged { project.extensionMarks = merged }
    }
}

private final class DecorationSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}
