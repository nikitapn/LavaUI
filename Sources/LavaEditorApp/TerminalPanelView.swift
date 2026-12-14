import Foundation
import LavaTerminal
import LavaUI

/// The panel under the editor: its views, Problems, Extensions and Terminal, and —
/// on the terminal — a strip naming each one, and the one in front.
struct TerminalPanelView: View {
    @Bindable var session: EditorSession
    let appearance: EditorAppearance

    var body: some View {
        let theme = appearance.theme
        let panel = session.terminal
        let showsProblems = panel.content == .problems
        let showsLog = panel.content == .extensions
        let showsOutput = panel.content == .output
        let showsTerminal = panel.content == .terminal
        let problemCount = session.problemList.count
        let failures = session.extensionLog.unseenFailures
        return VStack(flexGrow: 1, spacing: 0) {
            HStack(padding: 5, alignment: .center, spacing: 4) {
                // The panel's two views. Problems does not need a shell, so
                // switching to it starts none; Terminal starts one if there
                // is none to show.
                pill(problemCount > 0 ? "PROBLEMS \(problemCount)" : "PROBLEMS",
                     isActive: showsProblems, theme: theme) { session.showProblems() }
                    .agentId("panel-problems")
                pill(failures > 0 ? "EXTENSIONS \(failures)" : "EXTENSIONS",
                     isActive: showsLog, theme: theme) { session.showExtensionLog() }
                    .agentId("panel-extensions")
                pill("OUTPUT", isActive: showsOutput, theme: theme) { session.showExtensionOutput() }
                    .agentId("panel-output")
                pill("TERMINAL", isActive: showsTerminal, theme: theme) {
                    if panel.tabs.isEmpty { session.newTerminal() } else { session.selectTerminal(panel.active) }
                }
                .agentId("panel-terminal")
                if showsTerminal {
                    Text("·", color: .muted, font: session.fonts.status)
                    ForEach(Array(panel.tabs.enumerated()), id: \.offset) { index, terminal in
                        tab(index, terminal, isActive: index == panel.active, theme: theme)
                    }
                    pill("+", isActive: false, theme: theme) { session.newTerminal() }
                        .agentId("terminal-new")
                }
                Spacer()
                if showsLog {
                    logFilter
                    if session.extensionLog.filter != nil, session.extensionLog.files != nil {
                        pill("Log File", isActive: false, theme: theme) { session.openExtensionLogFile() }
                            .agentId("extension-log-open-file")
                    }
                    pill("Reload", isActive: false, theme: theme) { session.reloadExtensions() }
                        .agentId("extension-log-reload")
                    pill("Copy", isActive: false, theme: theme) { session.copyExtensionLog() }
                        .agentId("extension-log-copy")
                    pill("Clear", isActive: false, theme: theme) { session.extensionLog.clear() }
                        .agentId("extension-log-clear")
                }
                if showsOutput {
                    if session.extensionOutput.channels.count > 1 { outputChannel }
                    if let server = session.shownLanguageServer {
                        let running = session.languageServers.running.contains(server)
                        pill(running ? "Restart" : "Start", isActive: false, theme: theme) {
                            session.languageServers.restart([server])
                        }
                        .agentId("language-server-restart")
                        if running {
                            pill("Stop", isActive: false, theme: theme) { session.languageServers.stop([server]) }
                                .agentId("language-server-stop")
                        }
                    }
                    pill("Copy", isActive: false, theme: theme) { session.copyExtensionOutput() }
                        .agentId("extension-output-copy")
                    pill("Clear", isActive: false, theme: theme) {
                        if let channel = session.extensionOutput.shown { session.extensionOutput.clear(channel) }
                    }
                    .agentId("extension-output-clear")
                }
                if showsTerminal, let current = panel.current {
                    pill("Kill", isActive: false, theme: theme) { session.closeTerminal(current) }
                        .agentId("terminal-kill")
                }
                pill("✕", isActive: false, theme: theme) { session.hideTerminal() }
                    .agentId("terminal-hide")
            }
            .background(theme.panel)
            if showsProblems {
                ProblemsView(session: session, appearance: appearance)
                    .flexGrow(1)
            } else if showsLog {
                ExtensionLogView(session: session, appearance: appearance)
                    .flexGrow(1)
            } else if showsOutput {
                ExtensionOutputView(session: session, appearance: appearance)
                    .flexGrow(1)
            } else if let current = panel.current, let font = panel.font ?? FontStore.default {
                TerminalGrid(
                    session: current, mono: font,
                    claimsKeyboard: false, background: theme.inset, foreground: theme.textPrimary
                )
                .flexGrow(1)
                .agentId("terminal-grid")
            } else {
                Spacer()
            }
        }
        .background(theme.inset)
    }

    /// Which output channel the Output view shows, when there is a choice.
    @ViewBuilder
    private var outputChannel: some View {
        let output = session.extensionOutput
        let items = output.channels.map { ComboBoxItem($0.title, tag: $0.key) }
        let box = ComboBox(
            selection: Binding(get: { output.shown?.key ?? "" }, set: { output.selected = $0 }),
            items: items, width: .pt(200)
        )
        if let font = session.fonts.status {
            box.font(font).agentId("extension-output-channel")
        } else {
            box.agentId("extension-output-channel")
        }
    }

    /// Which extension's lines the log shows: all, the editor's own, or one.
    @ViewBuilder
    private var logFilter: some View {
        let log = session.extensionLog
        let all = "\u{0}all"
        let items = [ComboBoxItem("All extensions", tag: all)]
            + session.extensionLogSources.map { ComboBoxItem(ExtensionLogView.title(of: $0), tag: $0) }
        let box = ComboBox(
            selection: Binding(get: { log.filter ?? all }, set: { log.filter = $0 == all ? nil : $0 }),
            items: items, width: .pt(180)
        )
        // The strip's size, not the document's: it sits among the pills.
        if let font = session.fonts.status {
            box.font(font).agentId("extension-log-filter")
        } else {
            box.agentId("extension-log-filter")
        }
    }

    /// A prompt's `user@host:/a/long/path` comes down to its last folder; a
    /// program's own title (vim, htop) is kept, cut to fit a tab.
    static func shortTitle(_ terminal: TerminalSession) -> String {
        var title = terminal.title
        if title == "LavaTerm" || title.isEmpty { return "shell" }
        if let colon = title.firstIndex(of: ":"), title[..<colon].contains("@") {
            let path = title[title.index(after: colon)...].trimmingCharacters(in: .whitespaces)
            title = path == "~" || path.isEmpty ? "~" : URL(fileURLWithPath: path).lastPathComponent
        }
        return title.count > 28 ? String(title.prefix(27)) + "…" : title
    }

    /// One terminal's name in the strip.
    private func tab(_ index: Int, _ terminal: TerminalSession, isActive: Bool, theme: Theme) -> some View {
        pill("\(index + 1): \(Self.shortTitle(terminal))", isActive: isActive, theme: theme) {
            session.selectTerminal(index)
        }
        .agentId("terminal-tab-\(index)")
    }

    /// Everything in the strip has the same shape: padding inside one node
    /// (padding before anything that paints, so the fill and the click are
    /// the same box), rounded, and a hover that the active tab does not get —
    /// selected wins over hovered, as in the sidebar.
    private func pill(
        _ title: String, isActive: Bool, theme: Theme, action: @escaping () -> Void
    ) -> some View {
        Text(
            title, color: isActive ? .primary : .secondary,
            font: isActive ? session.fonts.statusEmphasis : session.fonts.status,
            hoverFill: isActive ? .clear : theme.hover, cornerRadius: 5,
            onClick: action
        )
        .padding(EdgeInsets(top: 3, leading: 8, bottom: 3, trailing: 8))
        .background(isActive ? theme.inset : .clear)
        .cornerRadius(5)
        .cursor(.pointer)
    }
}
