import Foundation
import LavaDiffCore
import LavaExtensionProtocol
import LavaUI

struct LineActionReply {
    var actions: [LineAction] = []
    var message = ""
    /// Nil when the provider said nothing about problems this time,
    /// which leaves what it said before.
    var diagnostics: [Diagnostic]?
}

extension EditorSession {
    /// The actions to draw. The last answer for this document, moved to
    /// where its lines are now while a new answer is on its way.
    ///
    /// Showing nothing in between is what it used to do, and a hint takes a
    /// row of its own: every keystroke in a test file took every hint away,
    /// moving the code under them up, and a process start later put them
    /// back. Stale actions are drawn but not run — their handlers check the
    /// revision — and an action whose line was deleted is dropped.
    var currentLineActions: [Int: [EditorLineAction]] {
        guard let snapshot = actionSnapshot, snapshot.document == active.id,
              snapshot.path == (active.url?.path ?? "") else { return [:] }
        if snapshot.revision == revision || lineActions.isEmpty { return lineActions }
        if let shifted = shiftedLineActions, shifted.revision == revision { return shifted.actions }
        let diff = TextDiff(old: snapshot.text, new: active.text)
        var moved: [Int: [EditorLineAction]] = [:]
        for (line, actions) in lineActions {
            guard let now = diff.newLine(forOld: line) else { continue }
            moved[now, default: []] += actions
        }
        shiftedLineActions = (revision, moved)
        return moved
    }

    func scheduleLineActionDiscovery() {
        discoveryTimer?.cancel()
        let owner = LanguageSessionRef(self)
        let timer = DispatchWorkItem {
            MainQueue.async { owner.session?.refreshLineActions() }
        }
        discoveryTimer = timer
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + 0.25, execute: timer)
    }

    func refreshLineActions() {
        let path = active.url?.path ?? ""
        let text = active.text
        if let previous = actionSnapshot, previous.document == active.id, previous.revision == revision,
           previous.path == path, previous.text == text { return }
        guard !scanningActions else { return }
        let document = active.id
        let version = revision
        let providers = active.preview == nil ? extensions.commands.filter {
            $0.command.kind == .documentActions && $0.command.matches(language: active.language.rawValue, url: active.url)
        } : []
        guard !providers.isEmpty, text.utf8.count <= SelectionExtension.limit, let models = modelCommands else {
            // Nothing to ask: nothing to show, rather than an old answer.
            actionSnapshot = (document, version, path, text)
            lineActions = [:]
            return
        }
        // The snapshot and the actions change together, when the answer
        // arrives — until then the last answer goes on being drawn, moved
        // (see `currentLineActions`).
        scanningActions = true
        let owner = LanguageSessionRef(self)
        let root = extensionWorkspaceRoot, log = extensionLog.sink
        DispatchQueue.global(qos: .utility).async {
            var discovered: [(InstalledCommand, LineAction)] = []
            var reported: [(InstalledCommand, [Diagnostic])] = []
            for provider in providers {
                do {
                    let reply = try models.documentActions(provider, path: path, text: text, action: "", root: root)
                    discovered += reply.actions.map { (provider, $0) }
                    if let diagnostics = reply.diagnostics { reported.append((provider, diagnostics)) }
                } catch {
                    let message = (error as? LocalizedError)?.errorDescription ?? "\(error)"
                    log.failure("\(provider.command.title): \(message)", from: provider.extensionID)
                }
            }
            let results = discovered
            let problems = reported
            MainQueue.async {
                guard let session = owner.session else { return }
                session.scanningActions = false
                // Problems belong to the file, not to the tab in front, so
                // they are kept even when the answer for the tab is stale:
                // they were found in the text it had, and the next pass
                // replaces them.
                if !path.isEmpty {
                    let file = URL(fileURLWithPath: path).standardizedFileURL.path
                    for (provider, diagnostics) in problems {
                        session.problems.publish(
                            Self.problems(diagnostics, path: file, source: provider.command.title),
                            path: file, by: "\(provider.extensionID)/\(provider.command.id)")
                    }
                }
                guard session.active.id == document, session.revision == version,
                      session.active.text == text, session.active.url?.path == path else {
                    session.scheduleLineActionDiscovery()
                    return
                }
                session.actionGeneration &+= 1
                let generation = session.actionGeneration
                var lines: [Int: [EditorLineAction]] = [:]
                for (provider, action) in results {
                    lines[action.line, default: []].append(EditorLineAction(gutterPlay: action.gutterPlay, hint: action.hint) { [weak session] in
                        guard let session, session.actionGeneration == generation, session.active.id == document,
                              session.revision == version, session.active.text == text, session.active.url?.path == path else { return }
                        session.invokeLineAction(provider, path: path, text: text, action: action)
                    })
                }
                session.actionSnapshot = (document, version, path, text)
                session.lineActions = lines
                session.shiftedLineActions = nil
            }
        }
    }

    private func invokeLineAction(_ provider: InstalledCommand, path: String, text: String, action: LineAction) {
        guard !runningLineAction, let models = modelCommands else {
            if runningLineAction { notice = "An extension action is already running." }
            return
        }
        runningLineAction = true
        notice = "\(provider.command.title): \(action.id)…"
        let owner = LanguageSessionRef(self)
        let root = extensionWorkspaceRoot
        DispatchQueue.global(qos: .userInitiated).async {
            let message: String
            do {
                message = try models.documentActions(provider, path: path, text: text, action: action.id, root: root).message
            } catch { message = error.localizedDescription }
            MainQueue.async {
                owner.session?.runningLineAction = false
                owner.session?.notice = message
            }
        }
    }
}
