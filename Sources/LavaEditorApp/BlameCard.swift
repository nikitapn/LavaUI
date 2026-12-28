#if canImport(CoreGraphics)
import CoreGraphics
#endif
import Foundation
import LavaGitCore
import LavaUI

/// Each text section is independently selectable. Inline blame uses these
/// controllers to return focus to the document when the card closes.
struct CommitCardSelection {
    let attribution = EditorController()
    let title = EditorController()
    let message = EditorController()
    let hash = EditorController()

    var isFocused: Bool {
        attribution.isFocused || title.isFocused || message.isFocused || hash.isFocused
    }
}

/// Shared by the inline blame hint and the source control commit list.
struct CommitCard: View {
    let commit: GitBlameCommit
    /// The author as shown: "You" for `user.email`.
    let author: String
    let now: Date
    let selection: CommitCardSelection
    let appearance: EditorAppearance
    let fonts: EditorFonts
    let onHover: (Bool) -> Void

    var body: some View {
        var theme = appearance.documentTheme
        theme.controlPadding = 0
        let scale = appearance.scale
        let relative = BlameDate.relative(commit.date, now: now)
        let exact = BlameDate.exact(commit.date)
        let subject = commit.subject
        let message = commit.reflowedBody
        let commit = self.commit
        let copyStyle = ButtonStyle(background: theme.hover, hover: theme.selectionFill,
                                    pressed: theme.selectionFill, foreground: theme.textPrimary,
                                    cornerRadius: 6 * scale, padding: 6 * scale)
        return VStack(flexGrow: 1, padding: 16 * scale, spacing: 9 * scale) {
            selectable("\(author)  ·  \(relative)  ·  \(exact)", font: fonts.status,
                       color: theme.textSecondary, lines: 2, controller: selection.attribution)
                .agentId("blame-attribution")
            if !subject.isEmpty {
                selectable(subject, font: fonts.commitTitle, color: theme.textPrimary,
                           lines: 3, controller: selection.title)
                    .agentId("blame-subject")
            }
            if !message.isEmpty {
                selectable(message, font: fonts.commitBody, color: theme.textPrimary,
                           lines: 12, controller: selection.message)
                    .flexGrow(1)
                    .flexShrink(1)
                    .agentId("blame-message")
            }
            Divider(style: DividerStyle(spacing: 0, color: theme.border))
            HStack(alignment: .center, spacing: 8 * scale) {
                selectable(commit.shortOID, font: fonts.statusEmphasis, color: theme.accent,
                           lines: 1, controller: selection.hash, wraps: false)
                    .flexGrow(1)
                    .flexShrink(1)
                    .agentId("blame-hash")
                Button("Copy Hash", style: copyStyle, font: fonts.statusEmphasis) {
                    ClipboardBridge.write(commit.oid)
                }
                .agentId("blame-copy")
            }
        }
        .theme(theme)
        .onHover(onHover)
        .agentId("commit-card")
    }

    private func selectable(_ text: String, font: UIFont?, color: Color, lines: Int,
                            controller: EditorController, wraps: Bool = true) -> EditorView {
        EditorView(text: .constant(text), isReadOnly: true,
                   style: CodeStyle(text: color, currentLine: .clear),
                   font: font, showLineNumbers: false, wraps: wraps,
                   visibleLines: lines, controller: controller, cursorBlink: false)
    }

    /// Not dismissed by a press outside it: it closes when the pointer has
    /// left both it and what it is about, and a click elsewhere goes to
    /// where it was aimed.
    static func style(_ appearance: EditorAppearance) -> OverlayStyle {
        let theme = appearance.documentTheme
        var style = OverlayStyle(background: theme.inset, border: theme.border,
                                 cornerRadius: 10 * appearance.scale, padding: 0)
        style.dismissesOnOutsidePress = false
        return style
    }

    /// Fits the card above the anchor when possible, and otherwise uses the
    /// side with more room.
    static func placement(scale: Float, _ anchor: @escaping @Sendable () -> CGRect?) -> OverlayPlacement {
        let gap: Float = 5
        return OverlayPlacement(preferredWidth: 680 * scale) { context in
            guard let hint = anchor() else { return context.anchor }
            let width = min(680 * scale, max(1, context.viewport.width - 2 * gap))
            let x = max(gap, min(Float(hint.minX), context.viewport.width - width - gap))
            let above = max(0, Float(hint.minY) - 2 * gap)
            let below = max(0, context.viewport.height - Float(hint.maxY) - 2 * gap)
            let wanted = min(340 * scale, context.idealSize.height)
            let goAbove = above >= wanted || above >= below
            let height = max(1, min(wanted, goAbove ? above : below))
            let y = goAbove ? Float(hint.minY) - gap - height : Float(hint.maxY) + gap
            return OverlayFrame(x: x, y: y, width: width, height: height)
        }
    }
}

/// The inline blame's card, over the hint it was opened from.
struct BlameCard: View {
    let card: BlameState.Card
    let state: BlameState
    let appearance: EditorAppearance
    let fonts: EditorFonts

    var body: some View {
        CommitCard(commit: card.commit, author: card.author, now: card.now,
                   selection: state.cardSelection, appearance: appearance, fonts: fonts,
                   onHover: { [state] inside in state.hoverCard(inside) })
            .agentId("inline-blame-card")
    }

    static func placement(_ anchor: EditorLineEndHintAnchor, scale: Float) -> OverlayPlacement {
        CommitCard.placement(scale: scale) { anchor.frame }
    }
}
