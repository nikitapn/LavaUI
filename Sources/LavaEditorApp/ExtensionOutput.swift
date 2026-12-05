import Foundation
import LavaUI
import Observation

/// Extensions' output channels (`ModelOutput.channel`): a build's log, as
/// it runs, line by line — what the Extension Log is for the editor's notes
/// and a model's prints, this is for what a model runs.
@Observable
final class ExtensionOutput {
    struct Line: Identifiable, Equatable {
        let id: Int
        let text: String
    }

    /// One channel: `extension/name`.
    final class Channel {
        let key: String
        let extensionID: String
        let name: String
        var lines: [Line] = []
        /// The last line, until its newline comes.
        var partial = ""

        init(key: String, extensionID: String, name: String) {
            self.key = key
            self.extensionID = extensionID
            self.name = name
        }

        var title: String { "\(extensionID): \(name)" }
    }

    /// Lines kept per channel: a long build's whole log, give or take; its
    /// start goes first.
    static let capacity = 20_000

    private(set) var channels: [Channel] = []
    /// Bumped by every change, so a view reading it redraws.
    private(set) var generation = 0
    /// The channel shown, by key; the first one when nil.
    var selected: String?
    @ObservationIgnored let scroll = ScrollPosition()
    @ObservationIgnored var rowHeight: Float = 20
    @ObservationIgnored var viewportHeight: Float = 0
    @ObservationIgnored private var nextID = 0

    var shown: Channel? {
        _ = generation
        return channels.first { $0.key == selected } ?? channels.first
    }

    func channel(_ name: String, of extensionID: String) -> Channel {
        let key = extensionID + "/" + name
        if let existing = channels.first(where: { $0.key == key }) { return existing }
        let channel = Channel(key: key, extensionID: extensionID, name: name)
        channels.append(channel)
        channels.sort { $0.key < $1.key }
        return channel
    }

    /// Adds `text` to the channel: whole lines become rows, a last line
    /// without its newline waits for the rest. Carriage returns go — a
    /// progress line rewriting itself is kept as its last state.
    func append(_ text: String, to channel: Channel) {
        let isShown = shown === channel
        let follows = !isShown || scroll.offset >= Float(channel.lines.count) * rowHeight - viewportHeight - rowHeight
        var buffer = channel.partial + text
        var added: [Line] = []
        while let newline = buffer.firstIndex(of: "\n") {
            var line = String(buffer[..<newline])
            if let carriage = line.lastIndex(of: "\r") {
                line = carriage == line.index(before: line.endIndex) ? String(line.dropLast()) : String(line[line.index(after: carriage)...])
            }
            nextID += 1
            added.append(Line(id: nextID, text: Self.plain(line)))
            buffer = String(buffer[buffer.index(after: newline)...])
        }
        channel.partial = buffer
        guard !added.isEmpty else { return }
        channel.lines += added
        if channel.lines.count > Self.capacity { channel.lines.removeFirst(channel.lines.count - Self.capacity) }
        generation &+= 1
        if isShown, follows { scroll.scroll(to: max(0, Float(channel.lines.count) * rowHeight - viewportHeight)) }
    }

    func clear(_ channel: Channel) {
        channel.lines.removeAll()
        channel.partial = ""
        generation &+= 1
        if shown === channel { scroll.scroll(to: 0) }
    }

    /// Without terminal colour and cursor codes, which a build tool prints
    /// when it thinks it has a terminal.
    static func plain(_ line: String) -> String {
        guard line.contains("\u{1B}") else { return line }
        var out = ""
        var escaping = false, bracket = false
        for scalar in line.unicodeScalars {
            if escaping {
                if !bracket, scalar == "[" { bracket = true; continue }
                if scalar.value >= 0x40, scalar.value <= 0x7E { escaping = false; bracket = false }
                continue
            }
            if scalar == "\u{1B}" { escaping = true; continue }
            out.unicodeScalars.append(scalar)
        }
        return out
    }

    /// How a line is coloured: a compiler's error or warning, or plain.
    static func severity(of line: String) -> DiagnosticSeverity? {
        if line.contains(": error:") || line.contains(": fatal error:") || line.hasPrefix("FAILED:")
            || line.hasPrefix("ERROR") { return .error }
        if line.contains(": warning:") { return .warning }
        return nil
    }
}

extension EditorSession {
    /// A model's `ModelNotice.output`.
    func extensionOutputArrived(_ name: String, text: String, clear: Bool, show: Bool, from extensionID: String) {
        guard !name.isEmpty, name.count <= 100 else { return }
        let channel = extensionOutput.channel(name, of: extensionID)
        if clear { extensionOutput.clear(channel) }
        if !text.isEmpty { extensionOutput.append(text, to: channel) }
        // Brought up only for something the user just did: a build they
        // started, not one an extension started on its own.
        if show, extensionSettingsRelay.intent.allows(extensionID) {
            extensionOutput.selected = channel.key
            showExtensionOutput()
        }
    }

    /// View → Output: the panel on extensions' output channels.
    func showExtensionOutput() {
        terminal.content = .output
        setPanelOpen(true)
    }

    func copyExtensionOutput() {
        guard let channel = extensionOutput.shown else { return }
        ClipboardBridge.write(channel.lines.map(\.text).joined(separator: "\n"))
    }
}

/// The panel's Output view: one channel's lines, the newest at the bottom
/// and followed while the reader is there, errors and warnings coloured.
struct ExtensionOutputView: View {
    @Bindable var session: EditorSession
    let appearance: EditorAppearance

    var body: some View {
        let output = session.extensionOutput
        let font = session.fonts.document ?? session.fonts.tab ?? FontStore.default
        let rowHeight = ((font?.lineHeight ?? 18) + 2).rounded()
        output.rowHeight = rowHeight
        let theme = appearance.theme
        return VStack(flexGrow: 1, spacing: 0) {
            if let channel = output.shown, !channel.lines.isEmpty {
                ScrollView(.vertical, position: output.scroll) {
                    LazyVStack(channel.lines, rowHeight: rowHeight) { line in
                        Self.row(line, font: font, height: rowHeight, theme: theme)
                    }
                }
                .flexGrow(1)
                .onFrame { [output] frame in output.viewportHeight = frame.h }
                .agentId("extension-output-list")
            } else {
                Text(output.channels.isEmpty
                     ? "Nothing yet. What an extension runs — a build, a test run — writes here."
                     : "\(output.shown?.title ?? "This channel") has nothing in it.",
                     color: .muted, font: session.fonts.status)
                    .padding(EdgeInsets(top: 10, leading: 16, bottom: 10, trailing: 16))
                    .agentId("extension-output-empty")
                Spacer()
            }
        }
        .agentId("extension-output")
    }

    private static func row(_ line: ExtensionOutput.Line, font: UIFont?, height: Float, theme: Theme) -> some View {
        let color: Color = ExtensionOutput.severity(of: line.text)?.defaultColor ?? theme.textPrimary
        return Canvas(label: "extension-output-row", width: .pct(100), height: .pt(height)) { list, frame in
            guard let font else { return }
            let y = frame.y + (frame.h - font.lineHeight) / 2
            let x = frame.x + 12
            let room = max(0, frame.w - 20)
            list.pushClip(x: x, y: frame.y, w: room, h: frame.h)
            list.text(line.text, x: x - 4, y: y, w: max(room, font.shapedRun(line.text).width) + 8,
                      h: font.lineHeight, color: color, font: font)
            list.popClip()
        }
        .tooltip(line.text)
    }
}
