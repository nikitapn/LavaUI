import Foundation
import LavaGitCore
import LavaUI

/// A commit as a card: who and when, the hash, the whole message —
/// selectable, copyable and scrolled when long — and Copy Hash. The inline
/// blame's hover card, and a COMMITS row's.
struct CommitCard: View {
    let commit: GitBlameCommit
    /// The author as shown: "You" for `user.email`.
    let author: String
    let now: Date
    let controller: EditorController
    let appearance: EditorAppearance
    let font: UIFont?
    let onHover: (Bool) -> Void

    var body: some View {
        let theme = appearance.documentTheme
        let relative = BlameDate.relative(commit.date, now: now)
        let exact = BlameDate.exact(commit.date)
        let message = "\(author), \(relative) (\(exact))\n\(commit.shortOID)\n\n\(commit.reflowedMessage)"
        let commit = self.commit
        return VStack(flexGrow: 1, padding: 8, spacing: 4) {
            EditorView(text: .constant(message), isReadOnly: true,
                       style: CodeStyle(text: theme.textPrimary, currentLine: .clear),
                       font: font, showLineNumbers: false, wraps: true,
                       visibleLines: 20, controller: controller)
                .flexGrow(1)
                .agentId("blame-message")
            HStack(alignment: .center) {
                Spacer()
                Button("Copy Hash", font: font) { ClipboardBridge.write(commit.oid) }
                    .agentId("blame-copy")
            }
        }
        .theme(theme)
        .onHover(onHover)
        .agentId("commit-card")
    }

    /// Not dismissed by a press outside it: it closes when the pointer has
    /// left both it and what it is about, and a click elsewhere goes to
    /// where it was aimed.
    static func style(_ appearance: EditorAppearance) -> OverlayStyle {
        let theme = appearance.documentTheme
        var style = OverlayStyle(background: theme.panel, border: theme.border, cornerRadius: 8, padding: 0)
        style.dismissesOnOutsidePress = false
        return style
    }

    /// Up to 640 × 300, above `anchor` when there is room there or more room
    /// than below, its left edge at the anchor's.
    static func placement(_ anchor: @escaping @Sendable () -> CGRect?) -> OverlayPlacement {
        OverlayPlacement { context in
            guard let hint = anchor() else { return context.anchor }
            let gap: Float = 5
            let width = min(640, max(1, context.viewport.width - 2 * gap))
            let x = max(gap, min(Float(hint.minX), context.viewport.width - width - gap))
            let above = max(0, Float(hint.minY) - 2 * gap)
            let below = max(0, context.viewport.height - Float(hint.maxY) - 2 * gap)
            let wanted = min(300, context.idealSize.height)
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
    let font: UIFont?

    var body: some View {
        CommitCard(commit: card.commit, author: card.author, now: card.now,
                   controller: state.cardEditor, appearance: appearance, font: font,
                   onHover: { [state] inside in state.hoverCard(inside) })
            .agentId("inline-blame-card")
    }

    static func placement(_ anchor: EditorLineEndHintAnchor) -> OverlayPlacement {
        CommitCard.placement { anchor.frame }
    }
}
