import Foundation
import LavaAgentCore
import LavaTerminal
import LavaUI

/// The editor owns only the attached client. tmux owns the agent's PTY.
final class AgentTerminal {
    let agent: DetachedAgent
    let session: TerminalSession

    init(agent: DetachedAgent, session: TerminalSession) {
        self.agent = agent
        self.session = session
    }

    deinit { session.stop() }
}

extension EditorSession {
    var agentTerminals: [AgentTerminal] {
        documents.compactMap { document in
            if case .terminal(let terminal)? = document.preview?.content { return terminal }
            return nil
        }
    }

    var activeAgentTerminal: AgentTerminal? {
        guard documents.indices.contains(activeIndex),
              case .terminal(let terminal)? = documents[activeIndex].preview?.content else { return nil }
        return terminal
    }

    var agentTabLayout: AgentTabLayout? {
        guard tracksAgentTabs else { return nil }
        var tabs: [AgentTabLayout.Tab] = []
        var filesBefore = 0
        for document in documents {
            if case .terminal(let terminal)? = document.preview?.content {
                tabs.append(.init(id: terminal.agent.id, filesBefore: filesBefore))
            } else if document.url != nil {
                filesBefore += 1
            }
        }
        return AgentTabLayout(tabs: tabs, active: activeAgentTerminal?.agent.id)
    }

    func launchAgentTerminal(kind: AgentSession.Agent, conversation: String? = nil, name: String,
                             directory: URL, command: String) {
        guard let backend = detachedAgents else {
            notice = "Install tmux to open an interactive agent tab."
            return
        }
        let agent = DetachedAgent(id: UUID(), kind: kind.rawValue, conversation: conversation,
                                  name: name, directory: directory)
        do {
            try backend.launch(agent, command: command)
            openDetachedAgent(agent, backend: backend, isAttached: false)
        } catch {
            notice = "Could not start the agent. \(error.localizedDescription)"
        }
    }

    func openDetachedAgent(_ running: RunningDetachedAgent) {
        guard let backend = detachedAgents else { return }
        // Refresh because the sidebar's status can be up to one poll behind.
        guard let live = backend.sessions().first(where: { $0.id == running.id }) else {
            notice = "This agent has exited."
            return
        }
        openDetachedAgent(live.agent, backend: backend, isAttached: live.isAttached)
    }

    private func openDetachedAgent(_ agent: DetachedAgent, backend: DetachedAgents, isAttached: Bool) {
        if let terminal = agentTerminals.first(where: { $0.agent.id == agent.id && !$0.session.exited }) {
            bringForward(terminal.session)
            return
        }
        guard !isAttached else {
            notice = "This agent is attached in another LavaEditor window."
            return
        }
        documents.append(makeAgentTab(agent, backend: backend))
        tracksAgentTabs = true
        activate(documents.count - 1)
        focusActiveAgentTerminal()
        checkpointSession()
    }

    func restoreAgentTabs(layout override: AgentTabLayout? = nil) {
        tracksAgentTabs = false
        guard !isRemote, let layout = override ?? SessionPersistence.agentLayout(at: sessionDestination),
              !layout.tabs.isEmpty, let backend = detachedAgents else { return }
        let running = Dictionary(uniqueKeysWithValues: backend.sessions().map { ($0.id, $0) })
        let priorActive = active.id
        var next = documents
        if next.count == 1, next[0].url == nil, next[0].preview == nil, !next[0].isModified {
            next.removeAll()
        }
        var seen = Set<UUID>()
        var inserted = 0
        var hasOtherViewer = false
        var restoredActive: Int?
        for saved in layout.tabs {
            guard seen.insert(saved.id).inserted, let live = running[saved.id] else { continue }
            guard !live.isAttached else {
                hasOtherViewer = true
                continue
            }
            let tab = makeAgentTab(live.agent, backend: backend)
            let index = min(next.count, max(0, min(saved.filesBefore, documents.count)) + inserted)
            next.insert(tab, at: index)
            inserted += 1
            if layout.active == saved.id { restoredActive = tab.id }
        }
        // Another window may be the owner of this layout. Preserve its
        // checkpoint until this window opens an agent itself.
        tracksAgentTabs = !hasOtherViewer
        guard inserted > 0 else { return }
        documents = next
        activeIndex = documents.firstIndex { $0.id == (restoredActive ?? priorActive) } ?? 0
        focusActiveAgentTerminal()
    }

    func stopActiveAgent() {
        guard let agent = activeAgentTerminal?.agent, let backend = detachedAgents else { return }
        do {
            try backend.stop(agent)
        } catch {
            notice = "Could not stop the agent. \(error.localizedDescription)"
        }
    }

    private func makeAgentTab(_ agent: DetachedAgent, backend: DetachedAgents) -> EditorDocument {
        if terminal.font == nil, let editor = imageEditor {
            terminal.font = TerminalFont.load(into: editor, pixelSize: documentFont?.pixelSize ?? 15)
        }
        let shell = TerminalSession(workingDirectory: agent.directory, terminals: backend.viewer(for: agent))
        shell.keysBeforeShortcuts = true
        shell.declinesKey = TerminalPanel.editorKeeps
        shell.reportsWheelAsMouse = true
        let tab = AgentTerminal(agent: agent, session: shell)
        let title = agent.kind == "claude" ? "Claude" : "Codex"
        let document = EditorDocument(id: takeID(), url: nil, text: "",
                                      preview: DocumentPreview(terminal: tab, title: title, name: agent.name))
        let id = document.id
        let owner = LanguageSessionRef(self)
        FrameTasks.after { [weak shell] in
            guard let shell, let editor = owner.session,
                  editor.documents.contains(where: { $0.id == id }) else { return }
            shell.start { [weak shell] in
                guard let shell, let editor = owner.session,
                      let index = editor.documents.firstIndex(where: { $0.id == id }) else { return }
                if shell.exitCode != 0 {
                    editor.notice = "Could not attach to the agent terminal."
                } else if backend.sessions().contains(where: { $0.id == agent.id && $0.isAttached }) {
                    editor.notice = "This agent is attached in another LavaEditor window."
                }
                editor.close(index)
                editor.checkpointSession()
            }
            if editor.active.id == id { TerminalGrid.focus(shell) }
        }
        return document
    }

    /// The tab in front, if it is an agent's terminal, takes the keyboard —
    /// after the frame, once its grid is in the tree.
    func focusActiveAgentTerminal() {
        guard documents.indices.contains(activeIndex),
              case .terminal(let terminal)? = documents[activeIndex].preview?.content else { return }
        TerminalGrid.focus(terminal.session)
        FrameTasks.after { TerminalGrid.focus(terminal.session) }
    }

    /// `'…'` for a shell, whatever the text holds.
    static func shellQuoted(_ text: String) -> String {
        "'" + text.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }

    /// Reopen a managed pane or launch the terminal UI for a saved session.
    /// Live sessions in other terminals can still be followed by transcript.
    func openAgent(_ row: AgentRow) {
        let agent = row.session
        let name = agent.title.count > 40 ? String(agent.title.prefix(39)) + "…" : agent.title
        let managed = detachedAgents?.sessions() ?? []
        if let running = managed.first(where: { entry in
            entry.agent.kind == agent.agent.rawValue &&
                (entry.agent.conversation == agent.id ||
                 row.live.map { Self.process($0.pid, descendsFrom: entry.panePID) } == true)
        }) {
            openDetachedAgent(running)
            return
        }

        switch agent.agent {
        case .claude:
            if let live = row.live {
                if live.isBackground {
                    launchAgentTerminal(kind: .claude, conversation: agent.id, name: name,
                                        directory: agent.directory, command: "claude attach " + Self.shellQuoted(live.attachName))
                } else if let shell = terminal(running: live.pid) {
                    bringForward(shell)
                } else {
                    openSessionChat(agent)
                    notice = "This session runs in a terminal outside LavaEditor (pid \(live.pid))."
                }
            } else {
                launchAgentTerminal(kind: .claude, conversation: agent.id, name: name,
                                    directory: agent.directory, command: "claude --resume " + Self.shellQuoted(agent.id))
            }
        case .codex:
            // A newly launched Codex pane has a tmux ID before it has a
            // conversation ID. Keep its managed sidebar row as the entry point
            // while the worktree may contain a transcript it is still writing.
            let hasUnidentifiedPane = managed.contains {
                $0.agent.kind == "codex" && $0.agent.conversation == nil &&
                    BranchPicker.samePath($0.agent.directory, agent.directory)
            }
            if row.isCurrent || row.status != .stopped || hasUnidentifiedPane {
                openSessionChat(agent)
            } else {
                launchAgentTerminal(kind: .codex, conversation: agent.id, name: name,
                                    directory: agent.directory, command: "codex resume " + Self.shellQuoted(agent.id))
            }
        }
    }

    /// Shows the terminal `shell` lives in: its document tab, or its tab in
    /// the panel.
    func bringForward(_ shell: TerminalSession) {
        if let index = documents.firstIndex(where: { document in
            if case .terminal(let t)? = document.preview?.content { return t.session === shell }
            return false
        }) {
            activate(index)
            focusActiveAgentTerminal()
        } else if let index = terminal.tabs.firstIndex(where: { $0 === shell }) {
            if !terminal.isOpen { toggleTerminal() }
            selectTerminal(index)
        }
    }
}

/// The agent's terminal, filling its tab.
struct AgentTerminalView: View {
    let session: EditorSession
    let terminal: AgentTerminal
    let appearance: EditorAppearance

    var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            if let font = session.terminal.font ?? FontStore.default {
                TerminalGrid(session: terminal.session, mono: font, claimsKeyboard: false,
                             background: appearance.theme.inset, foreground: appearance.theme.textPrimary)
                    .flexGrow(1)
            }
        }
        .agentId("agent-terminal")
    }
}
