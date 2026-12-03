import LavaText

/// Colours for a `MarkdownView`.
public struct MarkdownStyle: Equatable {
    /// Colour of plain text.
    public var text: Color
    /// Colours for styled spans, indexed by `MarkdownSpanStyle`: heading, strong,
    /// emphasis, code, link, quote and strikethrough, in that order. A style past
    /// the end falls back to `text`.
    public var palette: [Color]

    /// Creates a style. `nil` takes colours from the current theme.
    public init(text: Color? = nil, palette: [Color]? = nil) {
        let theme = Environment.current.theme
        self.text = text ?? theme.textPrimary
        self.palette = palette ?? [
            theme.accent,         // heading
            theme.textPrimary,    // strong
            theme.textSecondary,  // emphasis
            theme.selected,       // code
            theme.accent,         // link
            theme.textDim,        // quote
            theme.textDim,        // strikethrough
        ]
    }

    func color(for style: MarkdownSpanStyle) -> Color {
        let index = style.rawValue
        return palette.indices.contains(index) ? palette[index] : text
    }
}

/// Read-only Markdown rendered as structured blocks (headings, paragraphs,
/// lists, tables, fenced code blocks, blockquotes, and thematic breaks).
public struct MarkdownView: View {
    /// The Markdown to render.
    public var source: String
    /// Colours for plain text and each span style.
    public var style: MarkdownStyle
    /// The base font, or `nil` for the environment's.
    public var font: UIFont?
    /// Called with the destination URL or path when the user clicks a link.
    public var onLink: ((String) -> Void)?

    /// Renders `source` as Markdown.
    public init(
        _ source: String,
        style: MarkdownStyle = MarkdownStyle(),
        font: UIFont? = nil,
        onLink: ((String) -> Void)? = nil
    ) {
        self.source = source
        self.style = style
        self.font = font
        self.onLink = onLink
    }

    /// The font body text is drawn in: `font`, or the environment's when that is `nil`.
    public var resolvedFont: UIFont? { font ?? Environment.current.font }

    public var body: some View {
        let blocks = MarkdownParser.parseBlocks(source)
        MarkdownBlockList(
            blocks: blocks,
            style: style,
            baseColor: style.text,
            font: resolvedFont,
            onLink: onLink
        )
    }
}

// MARK: - Block rendering

private struct MarkdownBlockList: View {
    var blocks: [MarkdownBlock]
    var style: MarkdownStyle
    var baseColor: Color
    var font: UIFont?
    var onLink: ((String) -> Void)?

    var body: some View {
        let theme = Environment.current.theme
        VStack(spacing: 10) {
            ForEach(Array(blocks.enumerated()), id: \.offset) { index, block in
                switch block {
                case .heading(let level, let content):
                    headingView(level: level, content: content, isFirst: index == 0, theme: theme)
                case .paragraph(let content):
                    MarkdownInlineLeaf(content, style: style, baseColor: baseColor, font: font, onLink: onLink)
                case .codeBlock(let language, let code):
                    codeBlockView(language: language, code: code, theme: theme)
                case .blockquote(let inner):
                    blockquoteView(inner: inner, theme: theme)
                case .list(let items):
                    listView(items: items, theme: theme)
                case .table(let headers, let alignments, let rows):
                    tableView(headers: headers, alignments: alignments, rows: rows, theme: theme)
                case .thematicBreak:
                    Divider(style: DividerStyle(thickness: 1, spacing: 4, color: theme.border))
                }
            }
        }
    }

    @ViewBuilder
    private func headingView(
        level: Int, content: MarkdownInlineText, isFirst: Bool, theme: Theme
    ) -> some View {
        let scale: Float = switch level {
        case 1: 1.5
        case 2: 1.3
        case 3: 1.15
        case 4: 1.05
        default: 1.0
        }
        let headingFont: UIFont? = (font ?? FontStore.default).map { base in
            FontStore.derived(from: base, pixelSize: base.pixelSize * scale)
        }
        let topPad: Float = isFirst ? 0 : (level <= 2 ? 10 : 6)
        VStack(spacing: level <= 2 ? 5 : 0) {
            MarkdownInlineLeaf(
                content,
                style: style,
                baseColor: style.color(for: .heading),
                font: headingFont,
                onLink: onLink
            )
            if level <= 2 {
                Divider(style: DividerStyle(thickness: 1, spacing: 0, color: theme.border.opacity(0.6)))
            }
        }
        .padding(.top, topPad)
    }

    private func codeBlockView(language: String?, code: String, theme: Theme) -> some View {
        let labelFont: UIFont? = (font ?? FontStore.default).map { base in
            FontStore.derived(from: base, pixelSize: max(11, base.pixelSize * 0.82))
        }
        return VStack(spacing: 0) {
            if let language, !language.isEmpty {
                Text(language, color: theme.textMuted, font: labelFont)
                    .padding(EdgeInsets(top: 5, leading: 10, bottom: 5, trailing: 10))
                Divider(style: DividerStyle(thickness: 1, spacing: 0, color: theme.border.opacity(0.6)))
            }
            Text(code.isEmpty ? " " : code, color: style.color(for: .code), font: font)
                .padding(EdgeInsets(top: 8, leading: 10, bottom: 8, trailing: 10))
        }
        .background(theme.inset)
        .border(theme.border, width: 1)
        .cornerRadius(6)
    }

    private func blockquoteView(inner: [MarkdownBlock], theme: Theme) -> some View {
        HStack(alignment: .stretch, spacing: 0) {
            VStack(spacing: 0) {}
                .frame(width: .point(3))
                .background(theme.accent.opacity(0.65))
            AnyView(
                MarkdownBlockList(
                    blocks: inner,
                    style: style,
                    baseColor: style.color(for: .quote),
                    font: font,
                    onLink: onLink
                )
            )
            .padding(EdgeInsets(top: 6, leading: 12, bottom: 6, trailing: 10))
            .flexGrow(1)
            .flexShrink(1)
        }
        .background(theme.inset.opacity(0.45))
        .cornerRadius(4)
    }

    private func listView(items: [MarkdownListItem], theme: Theme) -> some View {
        VStack(spacing: 10) {
            ForEach(Array(items.enumerated()), id: \.offset) { _, item in
                let marker = listMarker(for: item)
                let markerColor: Color = if let checked = item.checked {
                    checked ? theme.accent : theme.textMuted
                } else if item.ordered {
                    theme.textMuted
                } else {
                    theme.accent
                }
                HStack(alignment: .start, spacing: 8) {
                    Text(marker, color: markerColor, font: font)
                        .flexShrink(0)
                    MarkdownInlineLeaf(
                        item.content,
                        style: style,
                        baseColor: baseColor,
                        font: font,
                        onLink: onLink
                    )
                    .flexGrow(1)
                    .flexShrink(1)
                }
                .padding(.leading, Float(item.depth) * 18)
            }
        }
    }

    private func listMarker(for item: MarkdownListItem) -> String {
        if let checked = item.checked {
            return checked ? "☑" : "☐"
        }
        if item.ordered {
            return "\(item.index)."
        }
        switch item.depth % 3 {
        case 0: return "•"
        case 1: return "◦"
        default: return "▪"
        }
    }

    private func tableView(
        headers: [MarkdownInlineText],
        alignments: [MarkdownColumnAlignment],
        rows: [[MarkdownInlineText]],
        theme: Theme
    ) -> some View {
        let weights = columnWeights(headers: headers, rows: rows)
        return VStack(spacing: 0) {
            tableRow(
                cells: headers,
                alignments: alignments,
                weights: weights,
                cellBaseColor: style.color(for: .heading),
                background: theme.inset,
                theme: theme
            )
            if !rows.isEmpty {
                Divider(style: DividerStyle(thickness: 1, spacing: 0, color: theme.border))
            }
            ForEach(Array(rows.enumerated()), id: \.offset) { rowIndex, row in
                if rowIndex > 0 {
                    Divider(style: DividerStyle(thickness: 1, spacing: 0, color: theme.border.opacity(0.5)))
                }
                tableRow(
                    cells: row,
                    alignments: alignments,
                    weights: weights,
                    cellBaseColor: baseColor,
                    background: rowIndex % 2 == 1 ? theme.inset.opacity(0.3) : .clear,
                    theme: theme
                )
            }
        }
        .background(theme.panel.opacity(0.35))
        .border(theme.border, width: 1)
        .cornerRadius(6)
    }

    private func tableRow(
        cells: [MarkdownInlineText],
        alignments: [MarkdownColumnAlignment],
        weights: [Float],
        cellBaseColor: Color,
        background: Color,
        theme: Theme
    ) -> some View {
        let cols: [Int] = Array(0..<cells.count)
        return HStack(alignment: .stretch, spacing: 0) {
            ForEach(cols, id: \.self) { col in
                if col > 0 {
                    Divider(
                        .vertical,
                        style: DividerStyle(thickness: 1, spacing: 0, color: theme.border.opacity(0.55))
                    )
                }
                tableCell(
                    cells[col],
                    alignment: col < alignments.count ? alignments[col] : .left,
                    weight: col < weights.count ? weights[col] : 1,
                    baseColor: cellBaseColor
                )
            }
        }
        .background(background)
    }

    private func tableCell(
        _ cell: MarkdownInlineText,
        alignment: MarkdownColumnAlignment,
        weight: Float,
        baseColor: Color
    ) -> some View {
        let align: Alignment = switch alignment {
        case .left: .topLeading
        case .center: .top
        case .right: .topTrailing
        }
        return VStack(spacing: 0) {
            MarkdownInlineLeaf(
                cell,
                style: style,
                baseColor: baseColor,
                font: font,
                align: align,
                onLink: onLink
            )
        }
        .padding(EdgeInsets(top: 6, leading: 10, bottom: 6, trailing: 10))
        .frame(width: .point(0))
        .flexGrow(weight)
        .flexShrink(1)
    }

    /// Computes proportional column weights from cell content lengths so short
    /// key columns don't steal half the table from wide description columns.
    private func columnWeights(
        headers: [MarkdownInlineText],
        rows: [[MarkdownInlineText]]
    ) -> [Float] {
        let count = headers.count
        guard count > 0 else { return [] }
        var maxChars = headers.map { max(4, $0.text.count) }
        for row in rows {
            for col in 0..<min(count, row.count) {
                maxChars[col] = max(maxChars[col], row[col].text.count)
            }
        }
        return maxChars.map { chars in
            let clamped = Float(min(chars, 120))
            return max(1.0, clamped.squareRoot())
        }
    }
}

// MARK: - Inline rich text leaf

/// Single wrapping, span-styled text leaf backed by `LeafNode(kind: .markdown)`.
private struct MarkdownInlineLeaf: PrimitiveView {
    var content: MarkdownInlineText
    var style: MarkdownStyle
    var baseColor: Color
    var font: UIFont?
    var align: Alignment
    var onLink: ((String) -> Void)?

    init(
        _ content: MarkdownInlineText,
        style: MarkdownStyle,
        baseColor: Color,
        font: UIFont? = nil,
        align: Alignment = .topLeading,
        onLink: ((String) -> Void)? = nil
    ) {
        self.content = content
        self.style = style
        self.baseColor = baseColor
        self.font = font
        self.align = align
        self.onLink = onLink
    }

    var dumpDetail: String { "markdown \(content.text.count) chars" }

    func mountPrimitive() -> any AnyViewNode {
        let leaf = LeafNode(kind: .markdown, label: "MarkdownView", width: .auto, height: .auto)
        configure(leaf)
        leaf.installTextMeasure()
        return leaf
    }

    func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        guard let leaf = node as? LeafNode, leaf.kind == .markdown else { return mountPrimitive() }
        configure(leaf)
        if !leaf.usesTextMeasure { leaf.installTextMeasure() }
        leaf.markMeasureDirty()
        return leaf
    }

    private func configure(_ leaf: LeafNode) {
        leaf.text = content.text.isEmpty ? " " : content.text
        leaf.color = baseColor
        leaf.markdownSpans = content.spans
        leaf.markdownStyle = style
        leaf.font = font ?? Environment.current.font
        leaf.textAlign = align
        leaf.theme = Environment.current.theme
        leaf.label = "MarkdownView"

        let hasLinks = content.spans.contains { $0.style == .link && $0.url != nil }
        if let onLink, hasLinks {
            leaf.onClickLocal = { [weak leaf] lx, ly, _, _, _, button in
                guard button == 0, let url = leaf?.markdownLink(at: lx, ly) else { return }
                onLink(url)
            }
            leaf.onPointerHoverLocal = { [weak leaf] lx, ly in
                guard let leaf else { return }
                leaf.pointerCursor = leaf.markdownLink(at: lx, ly) != nil ? .pointer : nil
            }
        } else {
            leaf.onClickLocal = nil
            leaf.onPointerHoverLocal = nil
            leaf.pointerCursor = nil
        }
    }
}
