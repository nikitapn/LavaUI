import Foundation
import LavaUI

/// The panel's Extensions view: `ExtensionLog`, a line a row, drawn like
/// the Problems rows. Newest at the bottom, followed while the reader is
/// there.
struct ExtensionLogView: View {
    @Bindable var session: EditorSession
    let appearance: EditorAppearance

    private var log: ExtensionLog { session.extensionLog }
    private var theme: Theme { appearance.theme }

    var body: some View {
        let font = session.fonts.document ?? session.fonts.tab ?? FontStore.default
        let label = session.fonts.tab ?? FontStore.default
        let rowHeight = ((font?.lineHeight ?? 18) + 4).rounded()
        let entries = log.shown
        log.rowHeight = rowHeight
        return VStack(flexGrow: 1, spacing: 0) {
            if entries.isEmpty {
                Text(log.filter == nil
                     ? "Nothing yet. What a WASM extension's view or model prints, and why one stopped, shows here."
                     : "Nothing from \(ExtensionLogView.title(of: log.filter!)) since the log was cleared.",
                     color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 10, leading: 16, bottom: 10, trailing: 16))
                    .agentId("extension-log-empty")
                Spacer()
            } else {
                ScrollView(.vertical, position: log.scroll) {
                    LazyVStack(entries, rowHeight: rowHeight) { entry in
                        row(entry, font: font, label: label, height: rowHeight)
                    }
                }
                .flexGrow(1)
                .onFrame { [log] frame in log.viewportHeight = frame.h }
                .agentId("extension-log-list")
            }
        }
        .agentId("extension-log")
    }

    private func row(_ entry: ExtensionLog.Entry, font: UIFont?, label: UIFont?, height: Float) -> some View {
        let theme = self.theme
        let color: Color = switch entry.kind {
        case .output: theme.textPrimary
        case .warning: DiagnosticSeverity.warning.defaultColor
        case .failure: DiagnosticSeverity.error.defaultColor
        case .info: theme.textDim
        }
        let clock = ExtensionLog.clock(entry.time)
        return Canvas(label: "extension-log-row", width: .pct(100), height: .pt(height)) { list, frame in
            guard let font, let label else { return }
            let y = frame.y + (frame.h - font.lineHeight) / 2
            let labelY = frame.y + (frame.h - label.lineHeight) / 2
            var x = frame.x + 12
            let clockWidth = label.shapedRun(clock).width
            list.text(clock, x: x - 4, y: labelY, w: clockWidth + 8, h: label.lineHeight,
                      color: theme.textDim, font: label)
            x += clockWidth + 10
            let originWidth = label.shapedRun(entry.origin).width
            list.text(entry.origin, x: x - 4, y: labelY, w: originWidth + 8, h: label.lineHeight,
                      color: theme.textMuted, font: label)
            x += originWidth + 12
            let room = max(0, frame.w - x - 8)
            list.pushClip(x: x, y: frame.y, w: room, h: frame.h)
            list.text(entry.text, x: x - 4, y: y, w: max(room, font.shapedRun(entry.text).width) + 8,
                      h: font.lineHeight, color: color, font: font)
            list.popClip()
        }
        // Rows are cut at the panel's edge; the whole line is a hover away
        // (and Copy takes all of them).
        .tooltip(entry.text)
        .agentId("extension-log-row/\(entry.id)")
    }
}

extension ExtensionLogView {
    /// How the filter names a source.
    static func title(of source: String) -> String {
        source == ExtensionLog.editor ? "Editor" : source
    }
}

extension EditorSession {
    /// View → Extension Log: the panel on what extensions wrote.
    func showExtensionLog() {
        terminal.content = .extensions
        setPanelOpen(true)
        extensionLog.markSeen()
    }

    func copyExtensionLog() {
        ClipboardBridge.write(extensionLog.text)
    }

    /// The filtered source's file, in a tab — which follows the file as it
    /// grows, like any open file another program writes.
    func openExtensionLogFile() {
        guard let source = extensionLog.filter, let files = extensionLog.files else { return }
        let url = files.url(for: source)
        files.flush()
        guard FileManager.default.fileExists(atPath: url.path) else {
            notice = "\(ExtensionLogView.title(of: source)) has written nothing to \(url.path) yet."
            return
        }
        open([url])
    }

    /// The filter's choices: every source that wrote, and every extension
    /// installed, so one can be picked before it says anything.
    var extensionLogSources: [String] {
        let installed = Set(extensions.commands.map(\.extensionID))
        let all = Set(extensionLog.sources).union(installed)
        return all.sorted { a, b in
            a == ExtensionLog.editor ? b != ExtensionLog.editor : (b == ExtensionLog.editor ? false : a < b)
        }
    }
}
