import LavaText
import LavaUI

/// `:registers` / `:display`: one row per register that holds something,
/// as Vim prints them — how it pastes (`c`haracters, `l`ines, `b`lock), its
/// name, and its text on one line with breaks as `^J`. Shown where the
/// command line is, until the next key.
struct VimRegisterListView: View {
    let lines: [VimRegisterLine]
    let font: UIFont?
    let appearance: EditorAppearance

    /// More than this and the rest are summed up in the last row; a window
    /// that fills with registers stops being an editor.
    static let maxRows = 20

    var body: some View {
        let theme = appearance.theme
        let scale = appearance.scale
        let lineH = (font ?? FontStore.default)?.lineHeight ?? 18 * scale
        let shown = Array(lines.prefix(Self.maxRows))
        let hidden = lines.count - shown.count
        let rows = 1 + shown.count + (hidden > 0 ? 1 : 0) + 1
        let padV: Float = 6 * scale
        let height = padV * 2 + Float(rows) * lineH
        return VStack(spacing: 0) {
            Divider(style: .init(thickness: 1, color: theme.border))
            Canvas(label: "vim-registers", width: .pct(100), height: .pt(height)) { draw, frame in
                guard let font = font ?? FontStore.default else { return }
                let left = frame.x + 20 * scale
                let typeW = font.shapedRun("Type ").width
                let nameW = font.shapedRun("Name ").width
                let textX = left + typeW + nameW
                let textW = max(20, frame.x + frame.w - 14 * scale - textX)
                var y = frame.y + padV
                func row(_ type: String, _ name: String, _ text: String, color: Color) {
                    draw.text(type, x: left - 4, y: y, w: typeW + 8, h: lineH, color: theme.textMuted, font: font)
                    draw.text(name, x: left + typeW - 4, y: y, w: nameW + 8, h: lineH, color: theme.accent, font: font)
                    draw.pushClip(x: textX, y: y, w: textW, h: lineH)
                    draw.text(text, x: textX - 4, y: y, w: font.shapedRun(text).width + 8, h: lineH,
                              color: color, font: font)
                    draw.popClip()
                    y += lineH
                }
                row("Type", "Name", "Content", color: theme.textMuted)
                for line in shown {
                    row("  " + String(line.type), "\"" + String(line.name), line.text, color: theme.textPrimary)
                }
                if hidden > 0 { row("", "", "… and \(hidden) more", color: theme.textMuted) }
                draw.text("Press Enter or type a command to continue", x: left - 4, y: y,
                          w: frame.w, h: lineH, color: theme.textMuted, font: font)
            }
            .background(theme.panel)
        }
        .agentId("vim-registers")
    }
}
