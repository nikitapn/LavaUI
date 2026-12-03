import Foundation
import LavaGitCore
import LavaProjectCore
import LavaUI

/// What git says changed, and committing it — VS Code's Source Control view:
/// a message, a Commit button, then Staged Changes and Changes.
struct SourceControlPanel: View {
    @Bindable var session: EditorSession
    let project: ProjectSession
    let appearance: EditorAppearance

    /// Lucide glyphs (ISC), as SVG path data.
    enum Glyph {
        static let plus: [IconShape] = [.path("M5 12h14"), .path("M12 5v14")]
        static let minus: [IconShape] = [.path("M5 12h14")]
        static let discard: [IconShape] = [
            .path("M9 14 4 9l5-5"),
            .path("M4 9h10.5a5.5 5.5 0 0 1 5.5 5.5a5.5 5.5 0 0 1-5.5 5.5H11"),
        ]
        static let file: [IconShape] = [
            .path("M15 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7Z"),
            .path("M14 2v4a2 2 0 0 0 2 2h4"),
        ]
        static let refresh: [IconShape] = [
            .path("M3 12a9 9 0 0 1 9-9 9.75 9.75 0 0 1 6.74 2.74L21 8"), .path("M21 3v5h-5"),
            .path("M21 12a9 9 0 0 1-9 9 9.75 9.75 0 0 1-6.74-2.74L3 16"), .path("M8 16H3v5"),
        ]
        static let check: [IconShape] = [.path("M20 6 9 17l-5-5")]
    }

    var body: some View {
        let model = project.sourceControl
        let theme = appearance.theme
        let list = SourceControlList(project.changes)
        let rows = list.rows(collapsed: model.collapsed)
        let font = session.fonts.tab ?? FontStore.default
        let rowH = session.projectRowHeight
        let colors = GitMarkColors(appearance)
        // Read here, not in the rows the lazy list builds, so a move of the
        // selection alone redraws its highlight and buttons.
        let selection = model.selection
        // And the row under the pointer, whose buttons are drawn only there.
        let hovered = model.hovered
        let session = self.session, project = self.project
        let menuStyle = TabContextMenu.style(theme: theme)
        return VStack(flexGrow: 1, spacing: 0) {
            header(theme: theme)
            if !project.isInRepository {
                Text("This folder is not in a git repository.", color: .muted,
                     font: session.fonts.status)
                    .padding(EdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14))
            } else {
                commitBox(list: list, model: model, theme: theme)
                if let error = model.error { line(error, color: colors.deleted, id: "scm-error") }
                if let done = model.committed { line("Committed \(done)", color: colors.added, id: "scm-committed") }
                // The changes over the commits, as VS Code stacks its
                // sections; the split collapses rather than going away, so
                // the changes keep their scroll as COMMITS opens and closes.
                VSplitView(
                    fraction: Binding(get: { model.commitsFraction }, set: { model.commitsFraction = $0 }),
                    minTop: 60, minBottom: 80, collapsesBottom: model.commitsCollapsed
                ) {
                    ScrollView(.vertical, position: model.scroll) {
                        LazyVStack(rows, rowHeight: rowH) { entry in
                            row(entry, selected: selection.contains(entry.id), hovered: entry.id == hovered,
                                font: font, colors: colors, theme: theme, rowH: rowH)
                        }
                    }
                    .flexGrow(1)
                    .onFrame { [model] frame in model.viewportHeight = frame.h }
                    // A click on a row gives the list the keyboard; the arrows
                    // then walk it, showing each file's diff as they reach it.
                    .focusable(onKey: { event in
                        Self.handleKey(event, session: session, project: project, rowHeight: rowH)
                    })
                    .focused(Binding(get: { model.listFocused }, set: { model.listFocused = $0 }))
                    .agentId("scm-rows")
                } bottom: {
                    VStack(flexGrow: 1, spacing: 0) {
                        commitsHeader(font: font, theme: theme, rowH: rowH)
                        commitsList(font: font, colors: colors, theme: theme, rowH: rowH)
                    }
                }
                if model.commitsCollapsed {
                    commitsHeader(font: font, theme: theme, rowH: rowH)
                }
            }
        }
        .overlayLayer {
            Canvas(label: "scm-commit-hover", width: .pct(100), height: .pct(100)) { [model] _, _ in
                model.commitHover.tick()
            }
        }
        .overlay(
            isPresented: Binding(get: { model.commitHover.shown != nil },
                                 set: { if !$0 { model.commitHover.dismiss() } }),
            placement: CommitCard.placement(scale: appearance.scale) { [hover = model.commitHover] in
                hover.shown.map { CGRect(x: $0.point.x + 12, y: $0.point.y - 10, width: 1, height: 20) }
            },
            style: CommitCard.style(appearance)
        ) {
            if let shown = model.commitHover.shown, let log = project.log,
               let commit = log.commits.first(where: { $0.oid == shown.oid }) {
                CommitCard(commit: commit, author: commit.authorLabel(userEmail: log.userEmail), now: Date(),
                           selection: model.commitHover.selection, appearance: appearance,
                           fonts: session.fonts,
                           onHover: { [hover = model.commitHover] inside in hover.card(inside) })
                    .agentId("scm-commit-card")
            }
        }
        .overlay(
            isPresented: Binding(get: { model.menu != nil }, set: { if !$0 { model.menu = nil } }),
            placement: SourceControlMenu.placement(model.menu?.x ?? 0, model.menu?.y ?? 0),
            style: menuStyle.overlayStyle
        ) {
            if let menu = model.menu {
                SourceControlMenu(session: session, project: project, items: menu.items, style: menuStyle) {
                    model.menu = nil
                }
            }
        }
        .overlay(
            isPresented: Binding(get: { model.commitMenu != nil }, set: { if !$0 { model.commitMenu = nil } }),
            placement: SourceControlMenu.placement(model.commitMenu?.x ?? 0, model.commitMenu?.y ?? 0),
            style: menuStyle.overlayStyle
        ) {
            if let menu = model.commitMenu {
                CommitMenu(session: session, project: project, anchor: menu, style: menuStyle) {
                    model.commitMenu = nil
                }
            }
        }
        .agentId("source-control-panel")
    }

    // MARK: - Top

    private func header(theme: Theme) -> some View {
        HStack(padding: 0, alignment: .center, spacing: 8) {
            Text("Source Control", color: .primary, font: session.fonts.tabSelected, lineLimit: 1)
                .flexShrink(1)
            Spacer()
            iconButton(Glyph.refresh, tooltip: "Refresh", id: "scm-refresh", theme: theme) {
                project.refreshStatus()
            }
        }
        .padding(EdgeInsets(top: 10, leading: 14, bottom: 8, trailing: 8))
    }

    private func commitBox(list: SourceControlList, model: SourceControlModel, theme: Theme) -> some View {
        let branch = project.branch.map { " on '\($0)'" } ?? ""
        let commitsAll = list.staged.isEmpty && !list.changes.isEmpty
        let enabled = !model.busy && !list.isClean && list.conflicts.isEmpty
        let label = model.busy ? "Working…" : (commitsAll ? "Commit All" : "Commit")
        let session = self.session
        return VStack(padding: 0, spacing: 8) {
            TextField(
                text: Binding(get: { model.message }, set: { model.message = $0 }),
                placeholder: "Message (Enter to commit\(branch))",
                font: session.fonts.tab,
                onSubmit: { session.commit() }
            )
            .onKey { [project] event in
                // Down leaves the message for the list under it.
                guard event.key == KeyCode.down, event.mods == 0, !model.message.contains("\n")
                else { return false }
                return Self.enterList(session: session, project: project)
            }
            .focused(Binding(get: { model.messageFocused }, set: { model.messageFocused = $0 }))
            .agentId("scm-message")
            HStack(height: .pt(34 * appearance.scale), padding: 0, alignment: .center, spacing: 6, onClick: {
                if enabled { session.commit() }
            }) {
                Spacer()
                Icon(Glyph.check, size: 15, color: .white, strokeWidth: 2.4)
                Text(label, color: .white, font: session.fonts.tabSelected)
                Spacer()
            }
            .background(enabled ? theme.accent : theme.textDim)
            .cornerRadius(8)
            .cursor(enabled ? .pointer : .arrow)
            .tooltip(commitsAll ? "Nothing is staged: commit every change, new files included" : "Commit what is staged")
            .agentId("scm-commit")
        }
        .padding(EdgeInsets(top: 0, leading: 12, bottom: 10, trailing: 12))
    }

    private func line(_ text: String, color: Color, id: String) -> some View {
        Text(text, color: color, font: session.fonts.status)
            .padding(EdgeInsets(top: 0, leading: 14, bottom: 8, trailing: 14))
            .agentId(id)
    }

    private func iconButton(
        _ glyph: [IconShape], tooltip: String, id: String, theme: Theme,
        action: @escaping () -> Void
    ) -> some View {
        HStack(padding: 5, alignment: .center, onClick: action) {
            Icon(glyph, size: 15, color: theme.textSecondary, strokeWidth: 2)
        }
        .hoverBackground(theme.hover)
        .cornerRadius(6)
        .cursor(.pointer)
        .tooltip(tooltip)
        .agentId(id)
    }

    // MARK: - Commits

    /// A row of the COMMITS list: a commit, or one of an opened commit's files.
    private struct CommitEntry: Identifiable {
        let id: String
        let commit: Int
        let file: GitCommitFile?
    }

    private func commitsHeader(font: UIFont?, theme: Theme, rowH: Float) -> some View {
        let model = project.sourceControl
        let collapsed = model.commitsCollapsed
        let branch = project.branch ?? ""
        return Canvas(label: "scm-commits-header", width: .pct(100), height: .pt(rowH),
                      onTap: { model.commitsCollapsed.toggle() }) { list, frame in
            guard let font else { return }
            let midY = frame.y + frame.h / 2
            let textY = frame.y + (frame.h - font.lineHeight) / 2
            let chevron: IconShape = collapsed ? .path("m9 18 6-6-6-6") : .path("m6 9 6 6 6-6")
            list.strokeIcon([chevron], x: frame.x + 9, y: midY - 7, size: 14, color: theme.textSecondary)
            list.text("COMMITS", x: frame.x + 26 - 4, y: textY, w: frame.w, h: font.lineHeight,
                      color: theme.textPrimary, font: font)
            if !branch.isEmpty {
                let x = frame.x + 26 + font.shapedRun("COMMITS").width + 8
                list.text(branch, x: x - 4, y: textY, w: max(0, frame.w - x), h: font.lineHeight,
                          color: theme.textDim, font: font)
            }
        }
        .hoverBackground(theme.hover)
        .hoverInset(horizontal: 6, vertical: 1)
        .cornerRadius(5)
        .hoverSnap()
        .cursor(.pointer)
        .agentId("scm-commits-header")
    }

    @ViewBuilder
    private func commitsList(font: UIFont?, colors: GitMarkColors, theme: Theme, rowH: Float) -> some View {
        let model = project.sourceControl
        if let log = project.log, !log.commits.isEmpty {
            // Read here, not in the rows the lazy list builds, so an opened
            // commit's files and the selection redraw by themselves.
            let expanded = model.expandedCommits
            let changes = model.commitChanges
            let selection = model.commitSelection
            let entries = log.commits.enumerated().flatMap { index, commit -> [CommitEntry] in
                var out = [CommitEntry(id: commit.oid, commit: index, file: nil)]
                if expanded.contains(commit.oid), let files = changes[commit.oid]?.files {
                    out += files.map { CommitEntry(id: commit.oid + "\n" + $0.path, commit: index, file: $0) }
                }
                return out
            }
            let now = Date()
            let order = entries.map(\.id)
            ScrollView(.vertical, position: model.commitScroll) {
                LazyVStack(entries, rowHeight: rowH) { entry in
                    commitRow(entry, log: log, expanded: expanded.contains(log.commits[entry.commit].oid),
                              selected: selection.contains(entry.id), order: order, now: now,
                              font: font, colors: colors, theme: theme, rowH: rowH)
                }
            }
            .flexGrow(1)
            .agentId("scm-commits")
        } else {
            Text(project.log == nil ? "Reading commits…" : "No commits yet.", color: .muted,
                 font: session.fonts.status)
                .padding(EdgeInsets(top: 4, leading: 26, bottom: 8, trailing: 14))
            Spacer()
        }
    }

    private func commitRow(
        _ entry: CommitEntry, log: GitLog, expanded: Bool, selected: Bool, order: [String], now: Date,
        font: UIFont?, colors: GitMarkColors, theme: Theme, rowH: Float
    ) -> some View {
        let commit = log.commits[entry.commit]
        let session = self.session
        let model = project.sourceControl
        let byline = commit.authorLabel(userEmail: log.userEmail) + ", " + BlameDate.relative(commit.date, now: now)
        let isCommit = entry.file == nil
        return Canvas(label: isCommit ? "scm-commit" : "scm-commit-file",
                      width: .pct(100), height: .pt(rowH), onGesture: { gesture in
            // On the press, as the row always answered; a right press opens
            // the menu instead (an `onTap` would have taken that too).
            guard gesture.phase == .began else { return }
            model.commitHover.dismiss()
            if gesture.button == PointerButton.right {
                // The selected rows of the kind clicked — commits, or files —
                // when it lands among them; else this row alone.
                let ids = model.commitSelection.contextTargets(entry.id, order: order)
                let targets = ids.compactMap { Self.commitTarget($0, log: log, model: model) }
                    .filter { ($0.file == nil) == isCommit }
                model.commitMenu = CommitMenu.Anchor(commit: commit, file: entry.file, targets: targets,
                                                     x: gesture.windowX, y: gesture.windowY)
                return
            }
            guard gesture.button == PointerButton.left else { return }
            let extend = Self.extend(gesture.mods)
            if extend != .none {
                // Ctrl and Shift choose rows; only a plain click opens one.
                model.commitSelection.click(entry.id, extend: extend, order: order)
                return
            }
            if let file = entry.file, let changes = model.commitChanges[commit.oid] {
                session.compareCommitFile(commit.oid, changes: changes, file: file)
            } else {
                session.toggleCommit(commit.oid)
            }
        }, onHover: { inside in
            // Only a commit's own row has a card: its files are paths.
            if isCommit { model.commitHover.row(commit.oid, inside: inside) }
        }) { list, frame in
            guard let font else { return }
            if selected {
                list.roundedRect(x: frame.x + 6, y: frame.y + 1, w: frame.w - 12, h: frame.h - 2,
                                 color: theme.selectionFill, radius: 5)
            }
            let midY = frame.y + frame.h / 2
            let textY = frame.y + (frame.h - font.lineHeight) / 2
            if let file = entry.file {
                // One of the commit's files: name in its change's colour,
                // the folder dimmed, the letter at the end.
                let ink: Color
                switch file.change {
                case .added, .copied: ink = colors.added
                case .deleted: ink = colors.deleted
                default: ink = colors.modified
                }
                let name = (file.path as NSString).lastPathComponent
                let folder = (file.path as NSString).deletingLastPathComponent
                let right = frame.x + frame.w - Self.letterWidth
                let nameX = frame.x + 44
                let nameW = font.shapedRun(name).width
                list.pushClip(x: nameX, y: frame.y, w: max(0, right - nameX - 4), h: frame.h)
                list.text(name, x: nameX - 4, y: textY, w: nameW + 8, h: font.lineHeight, color: ink, font: font)
                let detail = file.oldPath.map { "← \($0)" } ?? folder
                if !detail.isEmpty {
                    list.text(detail, x: nameX + nameW + 8 - 4, y: textY, w: right, h: font.lineHeight,
                              color: theme.textDim, font: font)
                }
                list.popClip()
                let letter = file.change.letter
                let lw = font.shapedRun(letter).width
                list.text(letter, x: frame.x + frame.w - 14 - lw - 4, y: textY, w: lw + 8,
                          h: font.lineHeight, color: ink, font: font)
            } else {
                let chevron: IconShape = expanded ? .path("m6 9 6 6 6-6") : .path("m9 18 6-6-6-6")
                list.strokeIcon([chevron], x: frame.x + 9, y: midY - 7, size: 14, color: theme.textSecondary)
                let x = frame.x + 26
                let right = frame.x + frame.w - 10
                let subject = commit.subject
                let subjectW = font.shapedRun(subject).width
                list.pushClip(x: x, y: frame.y, w: max(0, right - x), h: frame.h)
                list.text(subject, x: x - 4, y: textY, w: subjectW + 8, h: font.lineHeight,
                          color: theme.textPrimary, font: font)
                list.text(byline, x: x + subjectW + 10 - 4, y: textY, w: right, h: font.lineHeight,
                          color: theme.textDim, font: font)
                list.popClip()
            }
        }
        .hoverBackground(selected ? .clear : theme.hover)
        .hoverInset(horizontal: 6, vertical: 1)
        .cornerRadius(5)
        .hoverSnap()
        .cursor(.pointer)
        // A commit has its card instead (`CommitHover`), which waits longer
        // and can be read in full; a file keeps its path as a tooltip.
        .tooltip(entry.file?.path ?? "")
        .agentId(entry.file == nil ? "scm-commit/\(commit.oid)" : "scm-commit-file/\(entry.id)")
    }

    /// A COMMITS row's id — `oid`, or `oid` + newline + path — as what it
    /// names. Nil for a row that has gone (its commit's files not read).
    fileprivate static func commitTarget(_ id: String, log: GitLog, model: SourceControlModel) -> CommitMenu.Target? {
        let parts = id.split(separator: "\n", maxSplits: 1).map(String.init)
        guard let commit = log.commits.first(where: { $0.oid == parts.first }) else { return nil }
        guard parts.count == 2 else { return CommitMenu.Target(commit: commit, file: nil) }
        guard let file = model.commitChanges[commit.oid]?.files.first(where: { $0.path == parts[1] }) else { return nil }
        return CommitMenu.Target(commit: commit, file: file)
    }

    // MARK: - Rows

    /// An action button drawn into a row, and what it does.
    private struct RowAction {
        var glyph: [IconShape]
        var run: () -> Void
    }

    private func actions(for row: SourceControlList.Row) -> [RowAction] {
        let session = self.session
        switch row {
        case .header(let group, _):
            let items = SourceControlList(project.changes).items(group)
            switch group {
            case .staged: return [RowAction(glyph: Glyph.minus) { session.unstage(items) }]
            case .changes: return items.isEmpty ? [] : [RowAction(glyph: Glyph.plus) { session.stage(items) }]
            case .conflicts: return []
            }
        case .item(let item):
            let url = project.repository?.root.appendingPathComponent(item.path)
            // A row's buttons act on every selected row when it is one of
            // them, as VS Code's do — its own group's, since that is what the
            // button means.
            let targets = Self.targets(of: item, project: project).filter { $0.group == item.group }
            var out: [RowAction] = []
            if item.change != .deleted, let url {
                out.append(RowAction(glyph: Glyph.file) { session.open([url]) })
            }
            switch item.group {
            case .staged:
                out.append(RowAction(glyph: Glyph.minus) { session.unstage(targets) })
            case .changes, .conflicts:
                if item.group == .changes {
                    out.append(RowAction(glyph: Glyph.discard) { session.requestDiscard(targets) })
                }
                // Staging a conflicted file is how git is told it is resolved.
                out.append(RowAction(glyph: Glyph.plus) { session.stage(targets) })
            }
            return out
        }
    }

    private static let actionWidth: Float = 24
    private static let letterWidth: Float = 26

    private func row(
        _ row: SourceControlList.Row, selected: Bool, hovered: Bool, font: UIFont?, colors: GitMarkColors,
        theme: Theme, rowH: Float
    ) -> some View {
        let model = project.sourceControl
        let key = row.id
        // Under the pointer only: on the selected rows too, a selection of
        // several was a column of buttons down the list.
        let actions = hovered ? actions(for: row) : []
        let session = self.session, project = self.project
        return Canvas(
            label: "scm-row", width: .pct(100), height: .pt(rowH),
            onGesture: { gesture in
                if gesture.phase == .began, gesture.button == PointerButton.right {
                    Self.openMenu(on: row, x: gesture.windowX, y: gesture.windowY, project: project)
                    return
                }
                guard gesture.phase == .ended, gesture.button == 0,
                      gesture.localX >= 0, gesture.localX < gesture.frame.w,
                      gesture.localY >= 0, gesture.localY < gesture.frame.h else { return }
                // Buttons are right-aligned, ahead of the letter column.
                let right = gesture.frame.w - Self.letterWidth
                let slot = Int((right - gesture.localX) / Self.actionWidth)
                if gesture.localX < right, slot >= 0, slot < actions.count {
                    actions[actions.count - 1 - slot].run()
                    return
                }
                switch row {
                case .header(let group, _):
                    if model.collapsed.contains(group) { model.collapsed.remove(group) }
                    else { model.collapsed.insert(group) }
                case .item(let item):
                    let extend = Self.extend(gesture.mods)
                    model.selection.click(key, extend: extend, order: Self.itemOrder(project))
                    // Ctrl and Shift choose rows; only a plain click opens one.
                    if extend == .none { session.compareChange(item) }
                    model.listFocused = true
                }
            },
            onHover: { inside in
                if inside { model.hovered = key } else if model.hovered == key { model.hovered = nil }
            }
        ) { list, frame in
            guard let font else { return }
            if selected {
                list.roundedRect(x: frame.x + 6, y: frame.y + 1, w: frame.w - 12, h: frame.h - 2,
                                 color: theme.selectionFill, radius: 5)
            }
            let midY = frame.y + frame.h / 2
            let textY = frame.y + (frame.h - font.lineHeight) / 2
            var right = frame.x + frame.w - Self.letterWidth
            // The buttons, drawn where the gesture above looks for them.
            for (i, action) in actions.reversed().enumerated() {
                let x = right - Float(i + 1) * Self.actionWidth
                list.strokeIcon(action.glyph, x: x + 4, y: midY - 8, size: 16,
                                color: theme.textSecondary, strokeWidth: 2)
            }
            right -= Float(actions.count) * Self.actionWidth
            switch row {
            case .header(let group, let count):
                let chevronX = frame.x + 12
                let c = theme.textSecondary
                if model.collapsed.contains(group) {
                    list.line(x1: chevronX + 2, y1: midY - 4, x2: chevronX + 6, y2: midY, color: c)
                    list.line(x1: chevronX + 6, y1: midY, x2: chevronX + 2, y2: midY + 4, color: c)
                } else {
                    list.line(x1: chevronX, y1: midY - 2, x2: chevronX + 4, y2: midY + 2, color: c)
                    list.line(x1: chevronX + 4, y1: midY + 2, x2: chevronX + 8, y2: midY - 2, color: c)
                }
                list.text(group.title, x: frame.x + 26 - 4, y: textY, w: right, h: font.lineHeight,
                          color: theme.textPrimary, font: font)
                // The count as a pill in the letter column.
                let label = String(count)
                let w = max(20, font.shapedRun(label).width + 10)
                let px = frame.x + frame.w - 8 - w
                list.roundedRect(x: px, y: midY - 9, w: w, h: 18, color: theme.selectionFill, radius: 9)
                let tw = font.shapedRun(label).width
                list.text(label, x: px + (w - tw) / 2 - 4, y: textY, w: w, h: font.lineHeight,
                          color: theme.textSecondary, font: font)
            case .item(let item):
                let ink = colors.color(for: item)
                let nameX = frame.x + 30
                let name = String(item.name)
                let nameW = font.shapedRun(name).width
                list.pushClip(x: nameX, y: frame.y, w: max(0, right - nameX - 4), h: frame.h)
                list.text(name, x: nameX - 4, y: textY, w: nameW + 8, h: font.lineHeight,
                          color: ink, font: font)
                if !item.folder.isEmpty {
                    list.text(item.folder, x: nameX + nameW + 8 - 4, y: textY, w: right,
                              h: font.lineHeight, color: theme.textDim, font: font)
                }
                list.popClip()
                let letter = item.letter
                let lw = font.shapedRun(letter).width
                list.text(letter, x: frame.x + frame.w - 14 - lw - 4, y: textY, w: lw + 8,
                          h: font.lineHeight, color: ink, font: font)
            }
        }
        // Same chip as the explorer's; see `ProjectExplorer.row`.
        .hoverBackground(selected ? .clear : theme.hover)
        .hoverInset(horizontal: 6, vertical: 1)
        .cornerRadius(5)
        .hoverSnap()
        .cursor(.pointer)
        .agentId(key)
    }
}

extension SourceControlPanel {
    // MARK: - Selection

    /// The file rows in list order: what a Shift range runs over. Group
    /// headers are not selectable alongside files.
    fileprivate static func itemOrder(_ project: ProjectSession) -> [String] {
        SourceControlList(project.changes).rows(collapsed: project.sourceControl.collapsed).compactMap {
            if case .item = $0 { return $0.id } else { return nil }
        }
    }

    fileprivate static func items(_ ids: [String], project: ProjectSession) -> [SourceControlList.Item] {
        let byID = Dictionary(
            SourceControlList(project.changes).rows(collapsed: []).compactMap { row -> (String, SourceControlList.Item)? in
                if case .item(let item) = row { return (row.id, item) } else { return nil }
            },
            uniquingKeysWith: { first, _ in first }
        )
        return ids.compactMap { byID[$0] }
    }

    /// Every selected file when `item` is one of them, else `item` alone.
    fileprivate static func targets(of item: SourceControlList.Item, project: ProjectSession) -> [SourceControlList.Item] {
        let selection = project.sourceControl.selection
        let id = SourceControlList.Row.item(item).id
        guard selection.contains(id) else { return [item] }
        return items(selection.selected(in: itemOrder(project)), project: project)
    }

    fileprivate static func extend(_ mods: Int32) -> ListSelection.Extend {
        let shift = mods & KeyMods.shift != 0, control = mods & KeyMods.control != 0
        switch (shift, control) {
        case (true, true): return .addRange
        case (true, false): return .range
        case (false, true): return .toggle
        case (false, false): return .none
        }
    }

    /// A right click: on a file, the selection it lands in (or that file,
    /// now selected); on a group's header, all of the group's files.
    fileprivate static func openMenu(on row: SourceControlList.Row, x: Float, y: Float, project: ProjectSession) {
        let model = project.sourceControl
        let order = itemOrder(project)
        let targets: [SourceControlList.Item]
        switch row {
        case .header(let group, _):
            targets = SourceControlList(project.changes).items(group)
        case .item:
            targets = items(model.selection.contextTargets(row.id, order: order), project: project)
        }
        guard !targets.isEmpty else { return }
        model.menu = SourceControlMenu.Anchor(items: targets, x: x, y: y)
    }

    // MARK: - Keyboard

    /// From the message into the list: the first file is selected and its
    /// diff shown, and the list takes the keyboard.
    fileprivate static func enterList(session: EditorSession, project: ProjectSession) -> Bool {
        let model = project.sourceControl
        let rows = SourceControlList(project.changes).rows(collapsed: model.collapsed)
        guard let first = rows.first(where: { if case .item = $0 { return true } else { return false } })
                ?? rows.first else { return false }
        select(first.id, session: session, project: project, rowHeight: nil)
        model.listFocused = true
        return true
    }

    /// The same keys as the project tree and the search results
    /// (`ProjectTree.step`, a group being a folder of its files), and a file
    /// they reach shows its diff with the keyboard left here. On a file,
    /// Space stages or unstages it and moves on to the next in its group,
    /// Delete asks to discard it, and Enter opens it to work in; on a group,
    /// Enter and Space fold it. Up from the top row goes to the message.
    /// The discard question is a dialog with its own keys — see
    /// `DiscardDialog`.
    fileprivate static func handleKey(
        _ event: KeyEvent, session: EditorSession, project: ProjectSession, rowHeight: Float
    ) -> Bool {
        let model = project.sourceControl
        if event.mods == KeyMods.shift || event.mods == KeyMods.control {
            return handleSelectionKey(event, project: project, rowHeight: rowHeight)
        }
        guard event.mods == 0 else { return false }
        let list = SourceControlList(project.changes)
        let rows = list.rows(collapsed: model.collapsed)
        let page = max(1, Int(model.viewportHeight / max(1, rowHeight)) - 1)
        let current = rows.first { $0.id == model.selected }
        let key: ProjectTreeKey
        switch event.key {
        case KeyCode.up:
            if model.selected == nil || model.selected == rows.first?.id {
                model.messageFocused = true
                return true
            }
            key = .up
        case KeyCode.down: key = .down
        case KeyCode.left: key = .left
        case KeyCode.right: key = .right
        case KeyCode.home: key = .home
        case KeyCode.end: key = .end
        case KeyCode.pageUp: key = .pageUp(rows: page)
        case KeyCode.pageDown: key = .pageDown(rows: page)
        case KeyCode.enter, KeyCode.space, KeyCode.delete:
            switch current {
            case .header(let group, _)?:
                guard event.key != KeyCode.delete else { return true }
                if model.collapsed.remove(group) == nil { model.collapsed.insert(group) }
            case .item(let item)?:
                act(on: item, key: event.key, list: list, session: session, project: project,
                    rowHeight: rowHeight)
            case nil:
                break
            }
            return true
        default:
            return false
        }
        switch ProjectTree.step(key, from: model.selected,
                                in: list.navigationRows(collapsed: model.collapsed)) {
        case .select(let id):
            select(id, session: session, project: project, rowHeight: rowHeight)
        case .expand(let id), .collapse(let id):
            if let group = rows.first(where: { $0.id == id }).flatMap(Self.group(of:)) {
                if model.collapsed.remove(group) == nil { model.collapsed.insert(group) }
            }
        case .none:
            break
        }
        return true
    }

    /// Shift with Up, Down, Home or End grows the selection from the anchor,
    /// over files only; Ctrl+A selects every file.
    private static func handleSelectionKey(_ event: KeyEvent, project: ProjectSession, rowHeight: Float) -> Bool {
        let model = project.sourceControl
        let order = itemOrder(project)
        guard !order.isEmpty else { return false }
        if event.mods == KeyMods.control {
            guard event.key == KeyCode.a else { return false }
            model.selection.select(order.first)
            model.selection.click(order.last!, extend: .range, order: order)
            return true
        }
        let current = model.selection.focus.flatMap { order.firstIndex(of: $0) }
        let target: Int
        switch event.key {
        case KeyCode.up: target = max(0, (current ?? 0) - 1)
        case KeyCode.down: target = min(order.count - 1, (current ?? -1) + 1)
        case KeyCode.home: target = 0
        case KeyCode.end: target = order.count - 1
        default: return false
        }
        if current == nil { model.selection.select(order[target]) }
        model.selection.extend(to: order[target], order: order)
        let rows = SourceControlList(project.changes).rows(collapsed: model.collapsed)
        if let index = rows.firstIndex(where: { $0.id == order[target] }) {
            model.scroll.keepRowInSight(index, rowHeight: rowHeight, viewportHeight: model.viewportHeight)
        }
        return true
    }

    private static func act(
        on item: SourceControlList.Item, key: Int32, list: SourceControlList,
        session: EditorSession, project: ProjectSession, rowHeight: Float
    ) {
        let model = project.sourceControl
        let id = SourceControlList.Row.item(item).id
        let targets = Self.targets(of: item, project: project)
        switch key {
        case KeyCode.enter:
            guard item.change != .deleted, let root = project.repository?.root else { return }
            if session.visibleDiff != nil { session.closeDiff() }
            session.open([root.appendingPathComponent(item.path)])
            FrameTasks.after { [controller = session.controller] in controller.focus() }
        case KeyCode.space:
            // Chosen before the list changes: the status comes back from a
            // worker, and by then this row is gone from its group. Several
            // selected: they all go, and the selection with them.
            if targets.count > 1 {
                session.stage(targets.filter { $0.group != .staged })
                session.unstage(targets.filter { $0.group == .staged })
                model.selected = id
                return
            }
            let next = list.selectionAfterRemoving(id, collapsed: model.collapsed)
            if item.group == .staged { session.unstage([item]) } else { session.stage([item]) }
            if let next { select(next, session: session, project: project, rowHeight: rowHeight) }
        case KeyCode.delete:
            session.requestDiscard(targets)
        default:
            break
        }
    }

    private static func group(of row: SourceControlList.Row) -> SourceControlList.Group? {
        if case .header(let group, _) = row { return group }
        return nil
    }

    /// Selects row `id`, keeps it in sight, and shows a file's diff.
    private static func select(
        _ id: String, session: EditorSession, project: ProjectSession, rowHeight: Float?
    ) {
        let model = project.sourceControl
        model.selected = id
        let rows = SourceControlList(project.changes).rows(collapsed: model.collapsed)
        guard let index = rows.firstIndex(where: { $0.id == id }) else { return }
        if let rowHeight {
            model.scroll.keepRowInSight(index, rowHeight: rowHeight, viewportHeight: model.viewportHeight)
        }
        if case .item(let item) = rows[index] { session.compareChange(item) }
    }
}

extension GitMarkColors {
    func color(for item: SourceControlList.Item) -> Color {
        if item.group == .conflicts { return conflicted }
        if item.isUntracked { return added }
        switch item.change {
        case .added: return added
        case .deleted: return deleted
        case .updatedUnmerged: return conflicted
        default: return modified
        }
    }
}
