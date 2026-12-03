import XCTest
@testable import LavaText

final class OrgLexerTests: XCTestCase {
    private func lex(_ lines: [String]) -> [[String]] {
        let lexer = OrgLexer()
        var state = OrgLexer.initialState
        return lines.map { line in
            let (spans, next) = lexer.highlight(line, state: state)
            state = next
            let chars = Array(line)
            return spans.map { span in
                let name = HighlightName.name(at: span.styleIndex) ?? "#\(span.styleIndex)"
                return "\(name):" + String(chars[span.range])
            }
        }
    }

    func testHeadingsWithTodoPriorityAndTags() {
        let lines = [
            "* TODO [#A] Ship Org mode :editor:org:",
            "** DONE Finish phase 1",
            "*** Subheading",
        ]
        XCTAssertEqual(lex(lines), [
            [
                "org.heading.stars:*",
                "org.todo:TODO",
                "org.priority:[#A]",
                "org.heading.1:Ship Org mode ",
                "org.tag::editor:org:",
            ],
            [
                "org.heading.stars:**",
                "org.done:DONE",
                "org.heading.2:Finish phase 1",
            ],
            [
                "org.heading.stars:***",
                "org.heading.3:Subheading",
            ],
        ])
    }

    func testInlineEmphasisAndBoundaryRules() {
        let lines = [
            "Read *bold*, /italic/, _under_, +gone+, ~code~, =verb=.",
            "Ignore snake_case_name, https://a/b/c, and 2 * 3 * 4.",
        ]
        XCTAssertEqual(lex(lines), [
            [
                "org.bold:*bold*",
                "org.italic:/italic/",
                "org.underline:_under_",
                "org.strike:+gone+",
                "org.code:~code~",
                "org.code:=verb=",
            ],
            [],
        ])
    }

    func testLinksAndTimestamps() {
        let lines = [
            "See [[id:abc-123][Design Notes]] and [[https://orgmode.org]].",
            "Scheduled <2026-12-04 Fri 09:00> logged [2026-12-03 Thu].",
        ]
        XCTAssertEqual(lex(lines), [
            [
                "org.link.meta:[[id:abc-123][",
                "org.link:Design Notes",
                "org.link.meta:]]",
                "org.link.meta:[[",
                "org.link:https://orgmode.org",
                "org.link.meta:]]",
            ],
            [
                "org.timestamp.active:<2026-12-04 Fri 09:00>",
                "org.timestamp.inactive:[2026-12-03 Thu]",
            ],
        ])
    }

    func testListsCheckboxesAndTables() {
        let lines = [
            "- [ ] Pending *task*",
            "- [X] Done item",
            "| Name | Status |",
            "|------+--------|",
            "| *Org* | ~ok~ |",
        ]
        XCTAssertEqual(lex(lines), [
            ["org.list.bullet:-", "org.checkbox.unchecked:[ ]", "org.bold:*task*"],
            ["org.list.bullet:-", "org.checkbox.checked:[X]"],
            ["org.table.pipe:|", "org.table.pipe:|", "org.table.pipe:|"],
            ["org.table.rule:|------+--------|"],
            [
                "org.table.pipe:|",
                "org.bold:*Org*",
                "org.table.pipe:|",
                "org.code:~ok~",
                "org.table.pipe:|",
            ],
        ])
    }

    func testDrawerTitleAndSrcBlockDelegation() {
        let lines = [
            ":PROPERTIES:",
            ":ID: 1234",
            ":END:",
            "#+TITLE: Architecture",
            "#+begin_src swift",
            "let x = 42 /* block",
            "still comment */ return",
            "#+end_src",
            "Normal *bold* after",
        ]
        XCTAssertEqual(lex(lines), [
            ["org.drawer::PROPERTIES:"],
            ["org.property::ID:", "org.drawer: 1234"],
            ["org.drawer::END:"],
            ["org.meta:#+TITLE:", "org.heading.1:Architecture"],
            ["org.meta:#+begin_src swift"],
            ["keyword:let", "number:42", "comment:/* block"],
            ["comment:still comment */", "keyword:return"],
            ["org.meta:#+end_src"],
            ["org.bold:*bold*"],
        ])
    }
}
