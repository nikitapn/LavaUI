import Foundation
import LavaDiffCore
import LavaText
import LavaUI

/// Colours a diff is drawn in, light or dark to match the editor.
struct DiffColors {
    let added: Color
    let addedWord: Color
    let addedBar = Color(rgb24: 0x4c_9a_2a)
    let removed: Color
    let removedWord: Color
    let removedBar = Color(rgb24: 0xc4_3d_2f)
    /// Behind the blank rows that keep a line beside its counterpart.
    let filler: Color
    /// The hatching over them.
    let stripe: Color

    init(_ appearance: EditorAppearance) {
        let theme = appearance.theme
        if appearance.usesPaper {
            added = Color(rgb24: 0xe5_f2_d5)
            addedWord = Color(rgb24: 0xbf_e0_9c)
            removed = Color(rgb24: 0xfb_e2_dc)
            removedWord = Color(rgb24: 0xf2_b8_ab)
            filler = Color(rgb24: 0xf1_ea_df)
            stripe = Color(rgb24: 0xe2_d8_c8)
        } else {
            added = Color(rgb24: 0x1d_33_26)
            addedWord = Color(rgb24: 0x2d_57_3b)
            removed = Color(rgb24: 0x3a_1f_23)
            removedWord = Color(rgb24: 0x66_2c_33)
            filler = theme.inset
            stripe = Color(rgb24: 0x34_37_3f)
        }
    }
}

/// Two editors, old on the left and new on the right, scrolling as one.
///
/// The left one is read-only. The right one is the document itself when the
/// comparison is against its own text — edits there re-diff as you type —
/// and read-only otherwise (what is staged, a deleted file). Blank hatched
/// rows on either side keep a line beside its replacement; they are not text
/// in either file, so they take no number and no caret.
struct DiffPane: View {
    @Bindable var session: EditorSession
    let model: DiffModel
    let appearance: EditorAppearance
    /// The document editor's style, so both sides look like the editor.
    let style: CodeStyle

    var body: some View {
        let theme = appearance.theme
        let colors = DiffColors(appearance)
        let alignment = model.alignment
        var sideStyle = style
        sideStyle.gapFill = colors.filler
        sideStyle.gapStripe = colors.stripe
        sideStyle.placeholder = nil
        let newText = model.isEditable ? session.text : .constant(model.newText)
        // Both sides take the file's tab width, editable or not: it is how
        // the file is displayed, and the two sides must line up.
        let indentation = session.indentationFormat(for: model)
        let font = session.documentFont(tabSize: indentation.tabSize)
        return VStack(flexGrow: 1, spacing: 0) {
            toolbar(theme: theme, colors: colors)
            // A split, not two halves: one side is often the one being read
            // — a long line, a file worth widening — and the share is
            // remembered for the next comparison.
            HSplitView(
                fraction: Binding(get: { session.diffFraction }, set: { session.diffFraction = $0 }),
                minLeading: 160, minTrailing: 160
            ) {
                column(title: model.oldTitle, theme: theme) {
                    EditorView(
                        text: .constant(model.oldText),
                        isReadOnly: true,
                        highlighter: model.highlighter,
                        style: sideStyle,
                        font: font,
                        showLineNumbers: session.showLineNumbers,
                        wraps: false,
                        visibleLines: 24,
                        lineMarks: Self.marks(alignment.old, fill: colors.removed, bar: colors.removedBar, sign: "−"),
                        onZoom: { session.zoom(by: $0) },
                        lineGaps: alignment.old.gaps.map { EditorLineGap(line: $0.line, rows: $0.rows) },
                        rangeFills: alignment.old.words.map { EditorRangeFill(range: $0, color: colors.removedWord) },
                        scrollLink: model.scrollLink,
                        // The changes along both bars, at the same heights:
                        // the blank rows pad both sides to one length.
                        overviewMarks: true
                    )
                    .flexGrow(1)
                    .agentId("diff-old")
                }
            } trailing: {
                column(title: model.newTitle + (model.isEditable ? "" : " · read-only"), theme: theme) {
                  HStack(flexGrow: 1, spacing: 0) {
                    if model.sides != .other {
                        hunkButtons(model: model, font: font, theme: theme)
                    }
                    EditorView(
                        text: newText,
                        isReadOnly: !model.isEditable || session.active.hasInvalidUTF8,
                        highlighter: model.highlighter,
                        indentation: model.isEditable ? session.active.indentation : .none,
                        indentationFormat: model.isEditable ? indentation : nil,
                        followBuffer: model.isEditable ? session.active.followBuffer : nil,
                        highlightSource: model.isEditable ? session.active.highlightSource : nil,
                        style: sideStyle,
                        font: font,
                        showLineNumbers: session.showLineNumbers,
                        wraps: false,
                        visibleLines: 24,
                        decorations: model.isEditable ? session.languageDecorations() : [],
                        lineMarks: Self.marks(alignment.new, fill: colors.added, bar: colors.addedBar, sign: "+"),
                        controller: model.newController,
                        onZoom: { session.zoom(by: $0) },
                        semanticHighlights: model.isEditable ? session.languageHighlights() : nil,
                        lineGaps: alignment.new.gaps.map { EditorLineGap(line: $0.line, rows: $0.rows) },
                        rangeFills: alignment.new.words.map { EditorRangeFill(range: $0, color: colors.addedWord) },
                        scrollLink: model.scrollLink,
                        // The document's own history when this side is the
                        // document, so edits made here undo after Done.
                        stateStore: model.isEditable ? session.editorStates : nil,
                        stateKey: model.documentID,
                        overviewMarks: true
                    )
                    .flexGrow(1)
                    .agentId("diff-new")
                  }
                }
            }
        }
        .background(theme.inset)
    }

    // MARK: - Per-change buttons

    /// Lucide's arrow-right, plus and minus.
    private static let revertGlyph: [IconShape] = [.path("M5 12h14"), .path("m12 5 7 7-7 7")]
    private static let stageGlyph: [IconShape] = [.path("M5 12h14"), .path("M12 5v14")]
    private static let unstageGlyph: [IconShape] = [.path("M5 12h14")]
    private static let buttonSize: Float = 20

    /// What a change's buttons are, top to bottom: → puts the old lines back
    /// into the file (only where the new side is the file), + stages the
    /// change, − takes a staged one out of the index.
    private static func buttons(for model: DiffModel) -> [(glyph: [IconShape], tip: String, run: (EditorSession, DiffHunk) -> Void)] {
        switch model.sides {
        case .workingTree:
            var out: [(glyph: [IconShape], tip: String, run: (EditorSession, DiffHunk) -> Void)] = []
            if model.isEditable { out.append((revertGlyph, "Revert Change", { $0.revertHunk($1) })) }
            out.append((stageGlyph, "Stage Change", { $0.stageHunk($1) }))
            return out
        case .staged:
            return [(unstageGlyph, "Unstage Change", { $0.stageHunk($1) })]
        case .other:
            return []
        }
    }

    /// Where each change's block starts, in rows of the aligned sides: its
    /// first line on the new side, below every blank row above it. A blank
    /// row is placed at the end of the shorter half of a change, so the
    /// block's own does not count.
    private static func topRows(_ model: DiffModel) -> [Int] {
        let gaps = model.alignment.new.gaps
        return model.diff.hunks.map { hunk in
            hunk.new.lowerBound + gaps.reduce(0) { $1.line < hunk.new.lowerBound ? $0 + $1.rows : $0 }
        }
    }

    /// A strip at the inner edge of the new side with each change's
    /// buttons at its first row, moving with the editors' scroll — VS
    /// Code's, between its two sides.
    private func hunkButtons(model: DiffModel, font: UIFont?, theme: Theme) -> some View {
        let session = self.session
        let buttons = Self.buttons(for: model)
        let size = Self.buttonSize
        let lineH = font?.lineHeight ?? 18
        let link = model.scrollLink
        func layout(_ frame: CanvasFrame) -> [(y: Float, hunk: DiffHunk)] {
            let tops = Self.topRows(model)
            return zip(tops, model.diff.hunks).map { top, hunk in
                (frame.y + link.textInset + Float(top) * lineH - link.offsetY, hunk)
            }
        }
        return Canvas(
            label: "diff-hunk-buttons", width: .pt(size + 8), height: .pct(100),
            onGesture: { gesture in
                guard gesture.phase == .began, gesture.button == 0 else { return }
                let y = gesture.frame.y + gesture.localY
                for (top, hunk) in layout(gesture.frame) {
                    for (i, button) in buttons.enumerated() {
                        let by = top + Float(i) * (size + 2)
                        if y >= by, y < by + size {
                            button.run(session, hunk)
                            return
                        }
                    }
                }
            }
        ) { list, frame in
            list.pushClip(x: frame.x, y: frame.y, w: frame.w, h: frame.h)
            defer { list.popClip() }
            let height = Float(buttons.count) * (size + 2) - 2
            for (top, _) in layout(frame) where top + height > frame.y && top < frame.y + frame.h {
                list.roundedRect(x: frame.x + 4, y: top, w: size, h: height,
                                 color: theme.selectionFill, radius: 5)
                for (i, button) in buttons.enumerated() {
                    list.strokeIcon(button.glyph, x: frame.x + 4 + 3, y: top + Float(i) * (size + 2) + 3,
                                    size: size - 6, color: theme.textPrimary, strokeWidth: 2)
                }
            }
        }
        .cursor(.pointer)
        .tooltip(buttons.map(\.tip).joined(separator: " · "))
        .agentId("diff-hunk-buttons")
    }

    private static func marks(
        _ side: DiffAlignment.Side, fill: Color, bar: Color, sign: String
    ) -> [EditorLineMark] {
        side.changed.filter { !$0.isEmpty }.map {
            EditorLineMark(lines: $0, bar: bar, fill: fill, sign: sign)
        }
    }

    /// Half the width, a title over an editor. Halves by percentage, not by
    /// growing: an editor's natural width is its widest line, and two growing
    /// editors would split the room by how long their lines are.
    private func column<Content: View>(
        title: String, theme: Theme, @ViewBuilder _ content: () -> Content
    ) -> some View {
        VStack(spacing: 0) {
            HStack(padding: 6, alignment: .center, spacing: 0) {
                // One line, cut with "…": a title that wrapped on the
                // narrower side pushed that editor a row down, and the two
                // sides stopped lining up.
                Text(title, color: .secondary, font: session.fonts.status, lineLimit: 1)
                    .padding(.leading, 6)
                    .flexShrink(1)
                    .tooltip(title)
                Spacer()
            }
            .background(theme.panel)
            content()
        }
        .flexGrow(1)
        .flexShrink(1)
    }

    // MARK: - Bar

    private func toolbar(theme: Theme, colors: DiffColors) -> some View {
        let diff = model.diff
        let summary: String
        if diff.isEmpty {
            summary = diff.newlineAtEndChanged ? "Only the newline at the end differs" : "No changes"
        } else {
            let count = diff.hunks.count
            summary = "\(count) change\(count == 1 ? "" : "s")"
        }
        return HStack(padding: 6, alignment: .center, spacing: 8) {
            Text(summary, color: .primary, font: session.fonts.statusEmphasis)
                .padding(.leading, 10)
                .agentId("diff-summary")
            if !diff.isEmpty {
                Text("+\(diff.added)", color: colors.addedBar, font: session.fonts.status)
                    .agentId("diff-added")
                Text("−\(diff.removed)", color: colors.removedBar, font: session.fonts.status)
                    .agentId("diff-removed")
            }
            Spacer()
            Button("‹ Previous") { session.stepDiff(forward: false) }
                .agentId("diff-previous")
            Button("Next ›") { session.stepDiff(forward: true) }
                .agentId("diff-next")
            if let accept = model.proposalAccept {
                Button("Reject") { session.closeDiff() }
                    .agentId("diff-reject")
                Button("Accept") { accept() }
                    .agentId("diff-accept")
            } else {
                Button("Done") { session.closeDiff() }
                    .agentId("diff-done")
            }
        }
        .background(theme.panel)
    }
}
