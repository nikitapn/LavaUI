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
        /// The same lines as one buffer, each ending in a newline, for the
        /// read-only editor that shows them: kept alongside rather than
        /// joined per frame, which for a full channel is megabytes a frame.
        fileprivate(set) var text = ""
        /// `text`'s length in characters — where its end is, for following it.
        fileprivate(set) var characters = 0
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
    /// The editor showing a channel, and each channel's scroll and selection
    /// in it, so switching channels comes back to where the reader was.
    @ObservationIgnored let editor = EditorController()
    @ObservationIgnored let states = EditorStateStore()
    /// Channels to show from their end the next time they are drawn: one
    /// whose end was on screen when lines came, or that grew while hidden.
    @ObservationIgnored var following: Set<String> = []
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
        following.insert(key)
        return channel
    }

    /// Adds `text` to the channel: whole lines become rows, a last line
    /// without its newline waits for the rest. Carriage returns go — a
    /// progress line rewriting itself is kept as its last state.
    func append(_ text: String, to channel: Channel) {
        // Followed when its end is on screen, as a terminal does; a reader
        // scrolled up into it is left where they are.
        if shown !== channel || channel.characters == 0
            || editor.isOnScreen(channel.characters - 1, key: channel.key) {
            following.insert(channel.key)
        }
        var pieces = (channel.partial + text).split(separator: "\n", omittingEmptySubsequences: false)
        channel.partial = String(pieces.removeLast())
        guard !pieces.isEmpty else { return }
        var added: [Line] = []
        added.reserveCapacity(pieces.count)
        var buffer = ""
        var characters = 0
        for piece in pieces {
            var line = Substring(piece)
            if let carriage = line.lastIndex(of: "\r") {
                line = carriage == line.index(before: line.endIndex) ? line.dropLast() : line[line.index(after: carriage)...]
            }
            nextID += 1
            let plain = Self.plain(String(line))
            added.append(Line(id: nextID, text: plain))
            buffer += plain
            buffer += "\n"
            characters += plain.count + 1
        }
        channel.lines += added
        channel.text += buffer
        channel.characters += characters
        if channel.lines.count > Self.capacity {
            let dropped = channel.lines.prefix(channel.lines.count - Self.capacity)
            channel.lines.removeFirst(dropped.count)
            let bytes = dropped.reduce(0) { $0 + $1.text.utf8.count + 1 }
            channel.characters -= dropped.reduce(0) { $0 + $1.text.count + 1 }
            channel.text = String(decoding: channel.text.utf8.dropFirst(bytes), as: UTF8.self)
        }
        generation &+= 1
    }

    func clear(_ channel: Channel) {
        channel.lines.removeAll()
        channel.text = ""
        channel.characters = 0
        channel.partial = ""
        following.insert(channel.key)
        generation &+= 1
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
        ClipboardBridge.write(channel.text)
    }
}

/// The panel's Output view: one channel in a read-only editor — selectable,
/// searchable, scrolled sideways rather than cut off — with errors and
/// warnings coloured, the newest at the bottom and followed while the
/// reader is there.
struct ExtensionOutputView: View {
    @Bindable var session: EditorSession
    let appearance: EditorAppearance

    /// Whole lines a build or a server marks as an error or a warning:
    /// `severity(of:)` as patterns, plus clangd's own `E[` log lines.
    private static let rules = [
        HighlightRule(pattern: "^(.*: (fatal )?error:.*|FAILED:.*|ERROR.*|E\\[.*)$", styleIndex: 0, priority: 2),
        HighlightRule(pattern: "^.*: warning:.*$", styleIndex: 1, priority: 1),
    ]

    var body: some View {
        let output = session.extensionOutput
        let font = session.fonts.document ?? session.fonts.tab ?? FontStore.default
        let theme = appearance.theme
        // Every append bumps `generation`, which `shown` reads: this body runs
        // for each, and for a switch of channel.
        if let channel = output.shown { Self.follow(output, channel) }
        return VStack(flexGrow: 1, spacing: 0) {
            if let channel = output.shown, !channel.lines.isEmpty {
                EditorView(
                    text: .constant(channel.text),
                    isReadOnly: true,
                    rules: Self.rules,
                    style: CodeStyle(
                        text: theme.textPrimary, currentLine: theme.inset,
                        palette: [DiagnosticSeverity.error.defaultColor, DiagnosticSeverity.warning.defaultColor]
                    ),
                    font: font,
                    showLineNumbers: false,
                    wraps: false,
                    controller: output.editor,
                    onZoom: { session.zoom(by: $0) },
                    stateStore: output.states,
                    stateKey: channel.key,
                    cursorBlink: false
                )
                .flexGrow(1)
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

    /// Scrolls to the end once the editor holds the new text — a turn of
    /// the main queue later, as the text reaches it in the reconcile after
    /// this body.
    private static func follow(_ output: ExtensionOutput, _ channel: ExtensionOutput.Channel) {
        guard output.following.contains(channel.key) else { return }
        let box = FollowBox(output: output, channel: channel)
        MainQueue.async {
            let output = box.output, channel = box.channel
            guard output.shown === channel, output.following.remove(channel.key) != nil else { return }
            output.editor.reveal(range: channel.characters..<channel.characters)
        }
    }
}

/// Carries the output to the main queue's next turn; only touched there.
private final class FollowBox: @unchecked Sendable {
    let output: ExtensionOutput
    let channel: ExtensionOutput.Channel
    init(output: ExtensionOutput, channel: ExtensionOutput.Channel) {
        self.output = output
        self.channel = channel
    }
}
