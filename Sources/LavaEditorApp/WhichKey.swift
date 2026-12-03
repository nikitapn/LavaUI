import Foundation
import LavaUI

/// One key-binding hint shown inside the Doom-style which-key popup.
struct WhichKeyEntry: Equatable, Sendable {
    let key: String
    let label: String
    let isPrefix: Bool

    init(_ key: String, _ label: String, isPrefix: Bool = false) {
        self.key = key
        self.label = label
        self.isPrefix = isPrefix
    }
}

/// One page of hints for the currently pending key prefix (e.g. `SPC`, `SPC r`, `C-x`, `g`).
struct WhichKeyPage: Equatable, Sendable {
    let prefix: String
    let title: String
    let entries: [WhichKeyEntry]
}

/// Maps pending key chords and Vim prefixes to the completions LavaEditor
/// actually supports.
enum WhichKeyCatalog {
    private static let buffers = [
        (key: "B", label: "Switch buffer", command: "view.switch-buffer"),
        (key: "[", label: "Previous buffer", command: "view.previous-buffer"),
        (key: "]", label: "Next buffer", command: "view.next-buffer"),
        (key: "k", label: "Kill buffer", command: "file.close"),
        (key: "K", label: "Kill all buffers", command: "file.kill-all-buffers"),
        (key: "O", label: "Kill other buffers", command: "file.kill-other-buffers"),
        (key: "r", label: "Revert buffer", command: "file.revert"),
        (key: "N", label: "New empty buffer", command: "file.new"),
        (key: "s", label: "Save buffer", command: "file.save"),
        (key: "S", label: "Save all buffers", command: "file.save-all"),
    ]

    private static let toggles = [
        (key: "b", label: "Inline blame", command: "view.inline-blame"),
        (key: "d", label: "Changed-line backgrounds", command: "view.change-fills"),
        (key: "e", label: "Eldoc mode", command: "view.eldoc"),
        (key: "l", label: "Line numbers", command: "view.line-numbers"),
        (key: "t", label: "Sidebar", command: "view.sidebar"),
        (key: "T", label: "Tab bar", command: "view.tabs"),
        (key: "w", label: "Soft line wrapping", command: "view.wrap"),
    ]

    private static let commonCommands = Dictionary(uniqueKeysWithValues:
        [(" /", "view.search"), (" ff", "file.find-file"), (" pf", "file.find-project-file"),
         (" hrr", "app.reload-window")]
        + buffers.map { (" b\($0.key)", $0.command) }
        + toggles.map { (" t\($0.key)", $0.command) }
    )
    private static let localCommands = commonCommands.merging(OrgAction.leaderCommands) { command, _ in command }

    static func leaderCommands(includeNotes: Bool) -> [String: String] {
        includeNotes ? localCommands : commonCommands
    }

    static func page(for pending: String, includeNotes: Bool) -> WhichKeyPage? {
        guard !pending.isEmpty else { return nil }
        if pending == "C-x" {
            return WhichKeyPage(
                prefix: "C-x-",
                title: "<chord>",
                entries: [
                    .init("C-f", "Find file in directory"),
                    .init("f", "Find file in project"),
                    .init("b", "Toggle inline blame"),
                ]
            )
        }
        if pending == " " {
            var entries: [WhichKeyEntry] = [
                .init("/", "Search project"),
                .init("b", "+buffer", isPrefix: true),
                .init("f", "+file", isPrefix: true),
                .init("h", "+help", isPrefix: true),
                .init("p", "+project", isPrefix: true),
            ]
            if includeNotes {
                entries.append(.init("r", "+notes", isPrefix: true))
            }
            entries.append(.init("t", "+toggle", isPrefix: true))
            return WhichKeyPage(prefix: "SPC-", title: "<leader>", entries: entries)
        }
        if pending == " b" {
            return WhichKeyPage(
                prefix: "SPC b-",
                title: "+buffer",
                entries: buffers.map { .init($0.key, $0.label) }
            )
        }
        if pending == " f" {
            return WhichKeyPage(
                prefix: "SPC f-",
                title: "+file",
                entries: [.init("f", "Find file in directory")]
            )
        }
        if pending == " h" {
            return WhichKeyPage(prefix: "SPC h-", title: "+help",
                                entries: [.init("r", "+reload", isPrefix: true)])
        }
        if pending == " hr" {
            return WhichKeyPage(prefix: "SPC h r-", title: "+reload",
                                entries: [.init("r", "Reload window")])
        }
        if pending == " p" {
            return WhichKeyPage(
                prefix: "SPC p-",
                title: "+project",
                entries: [.init("f", "Find file in project")]
            )
        }
        if pending == " t" {
            return WhichKeyPage(
                prefix: "SPC t-",
                title: "+toggle",
                entries: toggles.map { .init($0.key, $0.label) }
            )
        }
        if pending == " r", includeNotes {
            return WhichKeyPage(
                prefix: "SPC r-",
                title: "+notes",
                entries: [
                    .init("/", OrgAction.search.rawValue),
                    .init("b", OrgAction.backlinks.rawValue),
                    .init("c", OrgAction.capture.rawValue),
                    .init("f", OrgAction.find.rawValue),
                    .init("i", OrgAction.insert.rawValue),
                    .init("r", OrgAction.random.rawValue),
                    .init("v", OrgAction.visit.rawValue),
                ]
            )
        }

        // Strip leading numeric count (e.g. `2d` -> `d`, `3g` -> `g`).
        let stripped = String(pending.drop(while: { $0.isASCII && $0.isNumber }))
        guard !stripped.isEmpty else { return nil }

        switch stripped {
        case "g":
            return WhichKeyPage(
                prefix: "g-",
                title: "+goto",
                entries: [
                    .init("g", "First line"),
                    .init("d", "Go to definition"),
                    .init("e", "End of previous word"),
                    .init("j", "Screen line down"),
                    .init("k", "Screen line up"),
                    .init("*", "Search word forward"),
                    .init("#", "Search word backward"),
                    .init("u", "+lowercase", isPrefix: true),
                    .init("U", "+uppercase", isPrefix: true),
                    .init("~", "+toggle case", isPrefix: true),
                ]
            )
        case "z":
            return WhichKeyPage(
                prefix: "z-",
                title: "+scroll",
                entries: [
                    .init("z", "Center line"),
                    .init(".", "Center (first non-blank)"),
                    .init("t", "Line to top"),
                    .init("b", "Line to bottom"),
                    .init("-", "Bottom (first non-blank)"),
                ]
            )
        case "d", "c", "y":
            let verb = stripped == "d" ? "delete" : (stripped == "c" ? "change" : "yank")
            return WhichKeyPage(
                prefix: "\(stripped)-",
                title: "+\(verb)",
                entries: [
                    .init(stripped, "Whole line"),
                    .init("w", "Word"),
                    .init("b", "Back word"),
                    .init("e", "End of word"),
                    .init("$", "To end of line"),
                    .init("0", "To start of line"),
                    .init("^", "To first non-blank"),
                    .init("i", "+inner object", isPrefix: true),
                    .init("a", "+around object", isPrefix: true),
                    .init("f", "Find char forward"),
                    .init("t", "Till char forward"),
                    .init("g", "+goto motion", isPrefix: true),
                ]
            )
        case "di", "da", "ci", "ca", "yi", "ya", "vi", "va":
            let scope = stripped.last == "i" ? "inner" : "around"
            return WhichKeyPage(
                prefix: "\(stripped)-",
                title: "+\(scope) object",
                entries: [
                    .init("w", "Word"),
                    .init("W", "WORD"),
                    .init("\"", "Double quotes"),
                    .init("'", "Single quotes"),
                    .init("`", "Backticks"),
                    .init("(", "Parentheses"),
                    .init("[", "Brackets"),
                    .init("{", "Braces"),
                    .init("<", "Angle brackets"),
                    .init("p", "Paragraph"),
                ]
            )
        case "m":
            return WhichKeyPage(
                prefix: "m-",
                title: "+mark",
                entries: [
                    .init("a-z", "Set local mark"),
                    .init("A-Z", "Set global mark"),
                ]
            )
        case "'", "`":
            return WhichKeyPage(
                prefix: "\(stripped)-",
                title: "+jump mark",
                entries: [
                    .init(stripped, "Last jump position"),
                    .init("a-z", "Jump to local mark"),
                    .init("A-Z", "Jump to global mark"),
                ]
            )
        default:
            return nil
        }
    }
}

/// Doom Emacs-inspired `which-key` minibuffer panel shown at the bottom of the
/// editor after a short pause while waiting for the next key in a chord.
struct WhichKeyView: View {
    let page: WhichKeyPage
    let font: UIFont?
    let appearance: EditorAppearance

    var body: some View {
        let theme = appearance.theme
        let scale = appearance.scale
        let mono = font ?? FontStore.default
        let lineH = mono?.lineHeight ?? (18 * scale)
        let rowSpacing: Float = 3 * scale
        let maxRows = 5
        let columns = max(1, min(4, (page.entries.count + maxRows - 1) / maxRows))
        let rows = max(1, (page.entries.count + columns - 1) / columns)
        let padV: Float = 8 * scale
        let padH: Float = 16 * scale
        let footerGap: Float = 6 * scale
        let height = padV * 2 + Float(rows) * (lineH + rowSpacing) + footerGap + lineH

        let keyColor = appearance.usesPaper ? Color(rgb24: 0x2e_7d_32) : Color(rgb24: 0x98_be_65)
        let prefixColor = appearance.usesPaper ? Color(rgb24: 0x7b_1f_a2) : Color(rgb24: 0xc6_78_dd)
        let actionColor = appearance.usesPaper ? Color(rgb24: 0x15_65_c0) : Color(rgb24: 0x51_af_ef)

        return VStack(spacing: 0) {
            Divider(style: .init(thickness: 1, color: theme.border))
            Canvas(label: "which-key", width: .pct(100), height: .pt(height)) { draw, frame in
                guard let mono else { return }
                let usableW = max(1, frame.w - padH * 2)
                let colW = usableW / Float(columns)
                let colonW = mono.shapedRun(" : ").width
                let maxKeyW = page.entries.map { mono.shapedRun($0.key).width }.max() ?? 24
                let keySlotW = max(maxKeyW, mono.shapedRun("SPC").width)

                for col in 0..<columns {
                    let baseX = frame.x + padH + Float(col) * colW
                    for row in 0..<rows {
                        let idx = col * rows + row
                        guard idx < page.entries.count else { break }
                        let entry = page.entries[idx]
                        let y = frame.y + padV + Float(row) * (lineH + rowSpacing)

                        let keyW = mono.shapedRun(entry.key).width
                        let keyX = baseX + (keySlotW - keyW)
                        draw.text(entry.key, x: keyX - 4, y: y, w: keyW + 8, h: lineH,
                                  color: keyColor, font: mono)
                        draw.text(" : ", x: baseX + keySlotW - 4, y: y, w: colonW + 8, h: lineH,
                                  color: theme.textMuted, font: mono)

                        let descX = baseX + keySlotW + colonW
                        let descW = max(20, colW - keySlotW - colonW - 12 * scale)
                        let descColor = entry.isPrefix ? prefixColor : actionColor
                        draw.pushClip(x: descX, y: y, w: descW, h: lineH)
                        draw.text(entry.label, x: descX - 4, y: y, w: descW + 8, h: lineH,
                                  color: descColor, font: mono)
                        draw.popClip()
                    }
                }

                // Bottom prefix bar: e.g. `SPC- <leader>`
                let footerY = frame.y + padV + Float(rows) * (lineH + rowSpacing) + footerGap
                let prefixW = mono.shapedRun(page.prefix).width
                draw.text(page.prefix, x: frame.x + padH - 4, y: footerY, w: prefixW + 8, h: lineH,
                          color: theme.textPrimary, font: mono)
                let titleX = frame.x + padH + prefixW + mono.shapedRun(" ").width
                let titleW = mono.shapedRun(page.title).width
                draw.text(page.title, x: titleX - 4, y: footerY, w: titleW + 8, h: lineH,
                          color: keyColor, font: mono)
            }
            .background(theme.panel)
        }
        .agentId("which-key")
    }
}
