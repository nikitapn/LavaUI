import Testing
@testable import LavaText

@Test func markdownRemovesInlineDelimitersAndMapsStyles() {
    let document = MarkdownParser.parse("Use **strong**, *careful*, and `code` text.")
    #expect(document.text == "Use strong, careful, and code text.")
    #expect(document.spans == [
        MarkdownSpan(range: 4..<10, style: .strong),
        MarkdownSpan(range: 12..<19, style: .emphasis),
        MarkdownSpan(range: 25..<29, style: .code),
    ])
}

@Test func markdownParsesBlocksListsLinksAndFences() {
    let source = """
    # Result
    - Read [the docs](https://example.com)
    > Keep this visible
    ```swift
    let answer = 42
    ```
    """
    let document = MarkdownParser.parse(source)
    #expect(document.text == "Result\n• Read the docs\n│ Keep this visible\nlet answer = 42")
    #expect(document.spans.contains(MarkdownSpan(range: 0..<6, style: .heading)))
    #expect(document.spans.contains(MarkdownSpan(range: 14..<22, style: .link, url: "https://example.com")))
    #expect(document.spans.contains { $0.style == .quote })
    #expect(document.spans.contains { $0.style == .code })
}

@Test func malformedMarkdownStaysVisible() {
    let document = MarkdownParser.parse("An **unfinished and [broken]( link")
    #expect(document.text == "An **unfinished and [broken]( link")
}

@Test func blocksParseTablesWithAlignmentsAndInlineCells() {
    let source = """
    | Owner | Role | Count |
    | --- | :---: | ---: |
    | `LavaText` | Parse **counts** | 12 |
    | `LavaUI` | Route \\| events | 3 |
    """
    let blocks = MarkdownParser.parseBlocks(source)
    guard case .table(let headers, let alignments, let rows) = blocks.first else {
        Issue.record("Expected table block, got \(blocks)")
        return
    }
    #expect(headers.map(\.text) == ["Owner", "Role", "Count"])
    #expect(alignments == [.left, .center, .right])
    #expect(rows.count == 2)
    #expect(rows[0][0] == MarkdownInlineText(text: "LavaText", spans: [MarkdownSpan(range: 0..<8, style: .code)]))
    #expect(rows[0][1].text == "Parse counts")
    #expect(rows[0][1].spans == [MarkdownSpan(range: 6..<12, style: .strong)])
    #expect(rows[1][1].text == "Route | events")
}

@Test func blocksParseBulletsOrderedNestedAndTaskLists() {
    let source = """
    - First item
      wrapped continuation
      - Nested bullet
        + Deeper bullet
    1. Ordered one
    2) Ordered two
    - [ ] Unchecked task
    - [x] Checked task
    """
    let blocks = MarkdownParser.parseBlocks(source)
    guard case .list(let items) = blocks.first else {
        Issue.record("Expected list block, got \(blocks)")
        return
    }
    #expect(items.count == 7)
    #expect(items[0].depth == 0)
    #expect(items[0].ordered == false)
    #expect(items[0].content.text == "First item wrapped continuation")
    #expect(items[1].depth == 1)
    #expect(items[1].content.text == "Nested bullet")
    #expect(items[2].depth == 2)
    #expect(items[3].ordered == true)
    #expect(items[3].index == 1)
    #expect(items[4].ordered == true)
    #expect(items[4].index == 2)
    #expect(items[5].checked == false)
    #expect(items[5].content.text == "Unchecked task")
    #expect(items[6].checked == true)
    #expect(items[6].content.text == "Checked task")
}

@Test func blocksJoinSoftWrappedParagraphLinks() {
    let source = """
    Synchronization problems. [Text mutation
    path](../../Sources/LavaText/TextEditingState.swift) · [Per-document editing
    state](../../Sources/LavaUI/EditorView.swift)
    """
    let blocks = MarkdownParser.parseBlocks(source)
    guard case .paragraph(let para) = blocks.first else {
        Issue.record("Expected paragraph block, got \(blocks)")
        return
    }
    #expect(para.text == "Synchronization problems. Text mutation path · Per-document editing state")
    let links = para.spans.filter { $0.style == .link }
    #expect(links.count == 2)
    #expect(links[0].url == "../../Sources/LavaText/TextEditingState.swift")
    #expect(links[1].url == "../../Sources/LavaUI/EditorView.swift")
}

@Test func blocksParseHeadingsFencesQuotesAndRules() {
    let source = """
    ## Using `LavaText` ##

    ---

    > Quoted line
    > - Quoted bullet

    ```swift
    let x = 1

    let y = 2
    ```
    """
    let blocks = MarkdownParser.parseBlocks(source)
    #expect(blocks.count == 4)

    guard case .heading(let level, let heading) = blocks[0] else {
        Issue.record("Expected heading")
        return
    }
    #expect(level == 2)
    #expect(heading.text == "Using LavaText")
    #expect(heading.spans == [MarkdownSpan(range: 6..<14, style: .code)])

    #expect(blocks[1] == .thematicBreak)

    guard case .blockquote(let inner) = blocks[2] else {
        Issue.record("Expected blockquote")
        return
    }
    #expect(inner.count == 2)

    guard case .codeBlock(let lang, let code) = blocks[3] else {
        Issue.record("Expected code block")
        return
    }
    #expect(lang == "swift")
    #expect(code == "let x = 1\n\nlet y = 2")
}

@Test func inlineHandlesSnakeCaseStrikethroughAutolinksAndEscapes() {
    let inline = MarkdownParser.parseInline(
        "Keep snake_case_var intact, ~~old~~, __bold__, _ital_, <https://example.com>, \\*lit\\*, ``a ` b``."
    )
    #expect(inline.text == "Keep snake_case_var intact, old, bold, ital, https://example.com, *lit*, a ` b.")
    #expect(inline.spans.contains { $0.style == .strikethrough })
    #expect(inline.spans.contains { $0.style == .strong })
    #expect(inline.spans.contains { $0.style == .emphasis })
    #expect(inline.spans.contains { $0.style == .link })
    #expect(inline.spans.contains { $0.style == .code })
}
