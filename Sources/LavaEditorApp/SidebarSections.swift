import LavaUI
import Observation

/// What a sidebar panel's sections are doing: which are folded and how the
/// open ones share the height (`SectionStack`). One per panel — the
/// Explorer's on `ProjectSession`, Source Control's on its model — so the
/// sections an extension adds later sit in the same state as the editor's
/// own and are folded and sized the same way.
@Observable
final class SidebarSections {
    var collapsed: Set<String>
    /// Written by the stack when a divider is let go, never during the drag.
    var weights: [String: Float] = [:]

    init(collapsed: Set<String> = []) {
        self.collapsed = collapsed
    }

    func isCollapsed(_ id: String) -> Bool { collapsed.contains(id) }

    func toggle(_ id: String) {
        if collapsed.remove(id) == nil { collapsed.insert(id) }
    }

    var weightsBinding: Binding<[String: Float]> {
        Binding(get: { [unowned self] in weights }, set: { [unowned self] in weights = $0 })
    }
}

/// A section's header: a chevron, the title in capitals as VS Code sets its
/// view panes, and a quieter detail after it — COMMITS and the branch. A click
/// folds the section.
struct SidebarSectionHeader: View {
    let id: String
    let title: String
    var detail: String = ""
    let collapsed: Bool
    let font: UIFont?
    let theme: Theme
    let rowHeight: Float
    let onToggle: () -> Void
    /// A refresh button at the end, for a section whose rows come from
    /// somewhere that cannot always say they changed.
    var onRefresh: (() -> Void)? = nil

    /// Lucide's `refresh-cw` (ISC).
    static let refreshGlyph: [IconShape] = [
        .path("M3 12a9 9 0 0 1 9-9 9.75 9.75 0 0 1 6.74 2.74L21 8"), .path("M21 3v5h-5"),
        .path("M21 12a9 9 0 0 1-9 9 9.75 9.75 0 0 1-6.74-2.74L3 16"), .path("M8 16H3v5"),
    ]

    var body: some View {
        HStack(height: .pt(rowHeight), padding: 0, alignment: .center, spacing: 0) {
            label
            if let onRefresh {
                Canvas(label: "\(id)-refresh", width: .pt(26), height: .pt(rowHeight), onTap: onRefresh) {
                    [theme] list, frame in
                    list.strokeIcon(Self.refreshGlyph, x: frame.x + (frame.w - 14) / 2, y: frame.y + (frame.h - 14) / 2,
                                    size: 14, color: theme.textSecondary, strokeWidth: 2)
                }
                .hoverBackground(theme.hover)
                .cornerRadius(5)
                .cursor(.pointer)
                .tooltip("Refresh")
                .agentId("\(id)-refresh")
                Spacer().frame(width: .pt(6))
            }
        }
    }

    private var label: some View {
        let title = title.uppercased(), detail = detail, collapsed = collapsed
        let font = font, theme = theme
        return Canvas(label: "\(id)-header", width: .pct(100), height: .pt(rowHeight), flexGrow: 1,
                      onTap: onToggle) { list, frame in
            guard let font else { return }
            let midY = frame.y + frame.h / 2
            let textY = frame.y + (frame.h - font.lineHeight) / 2
            let chevron: IconShape = collapsed ? .path("m9 18 6-6-6-6") : .path("m6 9 6 6 6-6")
            list.strokeIcon([chevron], x: frame.x + 9, y: midY - 7, size: 14, color: theme.textSecondary)
            list.text(title, x: frame.x + 26 - 4, y: textY, w: frame.w, h: font.lineHeight,
                      color: theme.textPrimary, font: font)
            if !detail.isEmpty {
                let x = frame.x + 26 + font.shapedRun(title).width + 8
                list.text(detail, x: x - 4, y: textY, w: max(0, frame.w - x), h: font.lineHeight,
                          color: theme.textDim, font: font)
            }
        }
        .hoverBackground(theme.hover)
        .hoverInset(horizontal: 6, vertical: 1)
        .cornerRadius(5)
        .hoverSnap()
        .cursor(.pointer)
        .agentId("\(id)-header")
    }
}

extension SectionStack {
    /// The sidebar's dividers: the panel's own colour, so a divider reads as
    /// a rule between sections rather than a gutter.
    static func sidebarStyle(_ theme: Theme) -> SplitStyle {
        SplitStyle(thickness: 5, background: theme.panel)
    }
}
