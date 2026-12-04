import Foundation
import LavaUI

/// The row of views at the top of the sidebar — VS Code's activity bar,
/// laid across rather than down, as VS Code itself does once the sidebar is
/// the only thing on that side.
struct ActivityBar: View {
    @Bindable var session: EditorSession
    let project: ProjectSession
    let appearance: EditorAppearance
    @Binding var isFocused: Bool

    /// Glyphs as SVG path data in a 24-unit box — Lucide's `files`, `search`
    /// and `git-branch` (ISC licence). Strings rather than hand-placed
    /// lines, so a glyph can be swapped for a design's without redrawing it.
    /// An extension's view draws the manifest's icon instead
    /// (`EditorSession.sidebarGlyph`).
    static func glyph(_ view: SidebarView) -> [IconShape] {
        switch view {
        case .explorer:
            return [
                .path("M15 2h-4a2 2 0 0 0-2 2v11a2 2 0 0 0 2 2h8a2 2 0 0 0 2-2V8"),
                .path("M16.706 2.706A2.4 2.4 0 0 0 15 2v5a1 1 0 0 0 1 1h5a2.4 2.4 0 0 0-.706-1.706z"),
                .path("M5 7a2 2 0 0 0-2 2v11a2 2 0 0 0 2 2h8a2 2 0 0 0 1.732-1"),
            ]
        case .search:
            return [.path("m21 21-4.34-4.34"), .circle(cx: 11, cy: 11, r: 8)]
        case .sourceControl:
            return [
                .path("M6 3v12"),
                .circle(cx: 18, cy: 6, r: 3),
                .circle(cx: 6, cy: 18, r: 3),
                .path("M18 9a9 9 0 0 1-9 9"),
            ]
        case .agents:
            // Lucide's `bot`.
            return [
                .path("M12 8V4H8"),
                .rect(x: 4, y: 8, width: 16, height: 12, rx: 2),
                .path("M2 14h2"), .path("M20 14h2"),
                .path("M15 13v2"), .path("M9 13v2"),
            ]
        case .extensionView:
            return EditorSession.extensionGlyph
        }
    }

    var body: some View {
        let theme = appearance.theme
        return HStack(height: .pt(38 * appearance.scale), padding: 0, alignment: .center, spacing: 4) {
            ForEach(session.sidebarViews, id: \.self) { view in
                item(view, theme: theme)
            }
            Spacer()
        }
        .padding(EdgeInsets(top: 0, leading: 10, bottom: 0, trailing: 10))
        .focusable(onKey: handleKey)
        .focused($isFocused)
    }

    private func handleKey(_ event: KeyEvent) -> Bool {
        guard event.mods == 0 else { return false }
        switch event.key {
        case KeyCode.left, KeyCode.right:
            let views = session.sidebarViews
            guard let index = views.firstIndex(of: session.sidebarView) else { return false }
            let step = event.key == KeyCode.left ? -1 : 1
            let next = index + step
            if views.indices.contains(next) { session.showSidebar(views[next]) }
        case KeyCode.down, KeyCode.enter:
            switch session.sidebarView {
            case .search: session.projectSearch.queryFocused = true
            case .explorer: project.treeFocused = true
            case .sourceControl:
                guard project.isInRepository else { return false }
                project.sourceControl.listFocused = true
            case .agents: return false
            case .extensionView(let key):
                guard let guest = session.sidebarGuest(key) else { return false }
                guest.takeFocus()
            }
        case KeyCode.escape:
            session.controller.focus()
        default:
            return false
        }
        return true
    }

    private func item(_ view: SidebarView, theme: Theme) -> some View {
        let selected = session.sidebarView == view
        let focused = selected && isFocused
        let badge = view == .sourceControl ? project.changes.count : 0
        let session = self.session
        let shapes = session.sidebarGlyph(view)
        let accent = theme.accent
        let ink = selected ? theme.textPrimary : theme.textSecondary
        let badgeFont = session.fonts.status ?? FontStore.default
        return Canvas(
            label: "activity-\(view.rawValue)", width: .pt(36 * appearance.scale), height: .pt(32 * appearance.scale),
            onTap: {
                if view == .search {
                    session.showProjectSearch()
                } else {
                    session.showSidebar(view)
                }
            }
        ) { list, frame in
            if selected {
                list.roundedRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h,
                                 color: theme.selectionFill, radius: 7)
            }
            if focused {
                list.strokedRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h,
                                 color: accent, radius: 7)
            }
            let size = 18 * appearance.scale
            list.strokeIcon(
                shapes, x: frame.x + (frame.w - size) / 2, y: frame.y + (frame.h - size) / 2,
                size: size, color: ink, strokeWidth: 2
            )
            // How many files have changes, on the git glyph — the number
            // that says whether there is anything to commit.
            if badge > 0, let font = badgeFont {
                let label = badge > 99 ? "99+" : String(badge)
                let w = max(14, font.shapedRun(label).width + 8)
                let h = 14 * appearance.scale
                let bx = frame.x + frame.w - w + 2, by = frame.y + frame.h - h + 1
                list.roundedRect(x: bx, y: by, w: w, h: h, color: accent, radius: h / 2)
                let tw = font.shapedRun(label).width
                list.text(label, x: bx + (w - tw) / 2 - 4, y: by + (h - font.lineHeight) / 2,
                          w: w, h: font.lineHeight, color: .white, font: font)
            }
        }
        .hoverBackground(selected ? .clear : theme.hover)
        .cornerRadius(7)
        .cursor(.pointer)
        .tooltip(session.sidebarTitle(view))
        .agentId("activity-\(view.rawValue)")
    }
}
